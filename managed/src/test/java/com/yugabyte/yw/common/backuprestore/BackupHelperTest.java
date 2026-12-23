package com.yugabyte.yw.common.backuprestore;

import static org.junit.Assert.assertEquals;
import static org.junit.Assert.assertFalse;
import static org.junit.Assert.assertNull;
import static org.junit.Assert.assertThrows;
import static org.junit.Assert.assertTrue;
import static org.mockito.ArgumentMatchers.any;
import static org.mockito.ArgumentMatchers.anyBoolean;
import static org.mockito.ArgumentMatchers.anyString;
import static org.mockito.ArgumentMatchers.argThat;
import static org.mockito.ArgumentMatchers.eq;
import static org.mockito.Mockito.doCallRealMethod;
import static org.mockito.Mockito.doNothing;
import static org.mockito.Mockito.doReturn;
import static org.mockito.Mockito.lenient;
import static org.mockito.Mockito.mock;
import static org.mockito.Mockito.never;
import static org.mockito.Mockito.times;
import static org.mockito.Mockito.verify;
import static org.mockito.Mockito.when;
import static play.mvc.Http.Status.INTERNAL_SERVER_ERROR;

import com.google.cloud.storage.StorageException;
import com.google.protobuf.ByteString;
import com.oracle.bmc.model.BmcException;
import com.yugabyte.yw.commissioner.Commissioner;
import com.yugabyte.yw.commissioner.Common.CloudType;
import com.yugabyte.yw.common.AWSUtil;
import com.yugabyte.yw.common.ApiUtils;
import com.yugabyte.yw.common.FakeDBApplication;
import com.yugabyte.yw.common.GCPUtil;
import com.yugabyte.yw.common.HostCloudDetector;
import com.yugabyte.yw.common.IAMTemporaryCredentialsProvider.IAMCredentialSource;
import com.yugabyte.yw.common.ModelFactory;
import com.yugabyte.yw.common.NodeCloudDetector;
import com.yugabyte.yw.common.NodeUniverseManager;
import com.yugabyte.yw.common.PlatformExecutorFactory;
import com.yugabyte.yw.common.PlatformServiceException;
import com.yugabyte.yw.common.TestUtils;
import com.yugabyte.yw.common.backuprestore.BackupUtil.PerBackupLocationKeyspaceTables;
import com.yugabyte.yw.common.backuprestore.BackupUtil.PerLocationBackupInfo;
import com.yugabyte.yw.common.backuprestore.ybc.YbcBackupUtil;
import com.yugabyte.yw.common.backuprestore.ybc.YbcBackupUtil.YbcBackupResponse;
import com.yugabyte.yw.common.config.RuntimeConfGetter;
import com.yugabyte.yw.common.config.UniverseConfKeys;
import com.yugabyte.yw.common.customer.config.CustomerConfigService;
import com.yugabyte.yw.common.replication.ValidateReplicationInfo;
import com.yugabyte.yw.common.utils.Pair;
import com.yugabyte.yw.forms.BackupRequestParams;
import com.yugabyte.yw.forms.BackupRequestParams.KeyspaceTable;
import com.yugabyte.yw.forms.BackupTableParams;
import com.yugabyte.yw.forms.RestoreBackupParams;
import com.yugabyte.yw.forms.RestoreBackupParams.ActionType;
import com.yugabyte.yw.forms.RestoreBackupParams.BackupStorageInfo;
import com.yugabyte.yw.forms.RestorePreflightParams;
import com.yugabyte.yw.forms.RestorePreflightResponse;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams.PrevYBSoftwareConfig;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams.SoftwareUpgradeState;
import com.yugabyte.yw.forms.backuprestore.AdvancedRestorePreflightParams;
import com.yugabyte.yw.forms.backuprestore.KeyspaceTables;
import com.yugabyte.yw.forms.backuprestore.RestoreItemsValidationParams;
import com.yugabyte.yw.models.Backup;
import com.yugabyte.yw.models.Backup.BackupCategory;
import com.yugabyte.yw.models.Backup.BackupVersion;
import com.yugabyte.yw.models.Customer;
import com.yugabyte.yw.models.CustomerTask;
import com.yugabyte.yw.models.Provider;
import com.yugabyte.yw.models.ProviderDetails;
import com.yugabyte.yw.models.Universe;
import com.yugabyte.yw.models.configs.CustomerConfig;
import com.yugabyte.yw.models.configs.CustomerConfig.ConfigState;
import com.yugabyte.yw.models.configs.data.CustomerConfigData;
import com.yugabyte.yw.models.configs.data.CustomerConfigStorageData;
import com.yugabyte.yw.models.configs.data.CustomerConfigStorageGCSData;
import com.yugabyte.yw.models.configs.data.CustomerConfigStorageS3Data;
import com.yugabyte.yw.models.helpers.CloudInfoInterface;
import com.yugabyte.yw.models.helpers.CrossCloudFederationTarget;
import com.yugabyte.yw.models.helpers.NodeDetails;
import com.yugabyte.yw.models.helpers.TaskType;
import com.yugabyte.yw.models.helpers.TimeUnit;
import com.yugabyte.yw.models.helpers.provider.AWSCloudInfo;
import com.yugabyte.yw.models.helpers.provider.OCICloudInfo;
import com.yugabyte.yw.models.helpers.provider.OnPremCloudInfo;
import java.io.File;
import java.nio.file.Files;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.Collections;
import java.util.HashMap;
import java.util.HashSet;
import java.util.List;
import java.util.Map;
import java.util.Optional;
import java.util.Set;
import java.util.UUID;
import java.util.concurrent.CancellationException;
import java.util.concurrent.atomic.AtomicInteger;
import junitparams.JUnitParamsRunner;
import junitparams.Parameters;
import lombok.extern.slf4j.Slf4j;
import org.apache.commons.collections4.MapUtils;
import org.apache.pekko.actor.CoordinatedShutdown;
import org.junit.Assume;
import org.junit.Before;
import org.junit.Test;
import org.junit.runner.RunWith;
import org.mockito.ArgumentCaptor;
import org.mockito.MockedStatic;
import org.mockito.Mockito;
import org.yb.CommonTypes.TableType;
import org.yb.CommonTypes.YQLDatabase;
import org.yb.master.MasterDdlOuterClass.ListTablesResponsePB.TableInfo;
import org.yb.master.MasterTypes.NamespaceIdentifierPB;
import org.yb.ybc.BackupServiceTaskEnabledFeaturesResponse;
import org.yb.ybc.CloudStoreSpec;
import play.libs.Json;

@Slf4j
@RunWith(JUnitParamsRunner.class)
public class BackupHelperTest extends FakeDBApplication {

  private Universe testUniverse;
  private Customer testCustomer;
  private BackupHelper spyBackupHelper;
  private CustomerConfigService mockConfigService;
  private RuntimeConfGetter mockRuntimeConfGetter;
  private ValidateReplicationInfo mockValidateReplicationInfo;
  private NodeUniverseManager mockNodeUniverseManager;
  private YbcBackupUtil mockYbcBackupUtil;
  private NodeCloudDetector mockNodeCloudDetector;
  private HostCloudDetector mockHostCloudDetector;

  @Before
  public void setup() {
    testCustomer = ModelFactory.testCustomer();
    testUniverse = ModelFactory.createUniverse(testCustomer.getId());
    mockConfigService = mock(CustomerConfigService.class);
    mockRuntimeConfGetter = mock(RuntimeConfGetter.class);
    mockCommissioner = mock(Commissioner.class);
    mockValidateReplicationInfo = mock(ValidateReplicationInfo.class);
    mockNodeUniverseManager = mock(NodeUniverseManager.class);
    mockYbcBackupUtil = mock(YbcBackupUtil.class);
    // Host cloud not detected unless a test says otherwise: the previous behaviour.
    mockHostCloudDetector = mock(HostCloudDetector.class);
    mockNodeCloudDetector = mock(NodeCloudDetector.class);
    spyBackupHelper =
        Mockito.spy(
            new BackupHelper(
                mockYbcManager,
                mockService,
                mockConfigService,
                mockRuntimeConfGetter,
                mockStorageUtilFactory,
                mockCommissioner,
                mockValidateReplicationInfo,
                mockNodeUniverseManager,
                mockYbcBackupUtil,
                mockGCPUtil,
                mockSoftwareUpgradeHelper,
                mockHostCloudDetector,
                mockNodeCloudDetector,
                app.injector().instanceOf(PlatformExecutorFactory.class),
                app.injector().instanceOf(CoordinatedShutdown.class)));
    when(mockStorageUtilFactory.getStorageUtil(eq("S3"))).thenReturn(mockAWSUtil);
    when(mockStorageUtilFactory.getStorageUtil(eq("NFS"))).thenReturn(mockNfsUtil);
    // The host's own credentials depend on the machine the test runs on; none unless a test says.
    doReturn(false)
        .when(spyBackupHelper)
        .hostHasAwsCredentials(any(CustomerConfigStorageS3Data.class));
    when(mockGCPUtil.hostHasGcpCredentials()).thenReturn(false);
  }

  private TableInfo getTableInfoYCQL(UUID tableUUID, String tableName, String keyspace) {
    return TableInfo.newBuilder()
        .setName(tableName)
        .setTableType(TableType.YQL_TABLE_TYPE)
        .setId(ByteString.copyFromUtf8(tableUUID.toString()))
        .setNamespace(
            NamespaceIdentifierPB.newBuilder()
                .setId(ByteString.copyFromUtf8(tableUUID.toString()))
                .setDatabaseType(YQLDatabase.YQL_DATABASE_CQL)
                .setName(keyspace)
                .build())
        .build();
  }

  private TableInfo getTableInfoYSQL(UUID tableUUID, String tableName, String keyspace) {
    return TableInfo.newBuilder()
        .setName(tableName)
        .setTableType(TableType.PGSQL_TABLE_TYPE)
        .setId(ByteString.copyFromUtf8(tableUUID.toString()))
        .setNamespace(
            NamespaceIdentifierPB.newBuilder()
                .setId(ByteString.copyFromUtf8(tableUUID.toString()))
                .setDatabaseType(YQLDatabase.YQL_DATABASE_PGSQL)
                .setName(keyspace)
                .build())
        .build();
  }

  @Test(expected = Test.None.class)
  public void testValidateBackupRequestYCQLSameKeyspaceValid() {
    List<KeyspaceTable> kTList = new ArrayList<>();
    KeyspaceTable kT1 = new KeyspaceTable();
    kT1.keyspace = "foo";
    UUID tableUUID1 = UUID.randomUUID();
    kT1.tableUUIDList.add(tableUUID1);
    kTList.add(kT1);

    KeyspaceTable kT2 = new KeyspaceTable();
    kT2.keyspace = "foo";
    UUID tableUUID2 = UUID.randomUUID();
    kT2.tableUUIDList.add(tableUUID2);
    kTList.add(kT2);
    UUID tableUUID3 = UUID.randomUUID();
    kT2.tableUUIDList.add(tableUUID3);

    List<TableInfo> ybClientTableList = new ArrayList<>();
    ybClientTableList.add(getTableInfoYCQL(tableUUID1, "table_1", "foo"));
    ybClientTableList.add(getTableInfoYCQL(tableUUID2, "table_2", "foo"));
    ybClientTableList.add(getTableInfoYCQL(tableUUID3, "table_3", "foo"));
    doReturn(ybClientTableList).when(spyBackupHelper).getTableInfosOrEmpty(any());
    doNothing().when(spyBackupHelper).validateTables(any(), any(), anyString(), any());
    spyBackupHelper.validateBackupRequest(kTList, testUniverse, TableType.YQL_TABLE_TYPE);
  }

  @Test(expected = Test.None.class)
  public void testValidateBackupRequestYCQLDifferentKeyspaceValid() {
    List<KeyspaceTable> kTList = new ArrayList<>();
    KeyspaceTable kT1 = new KeyspaceTable();
    kT1.keyspace = "foo";
    UUID tableUUID1 = UUID.randomUUID();
    kT1.tableUUIDList.add(tableUUID1);
    kTList.add(kT1);

    KeyspaceTable kT2 = new KeyspaceTable();
    kT2.keyspace = "bar";
    UUID tableUUID2 = UUID.randomUUID();
    kT2.tableUUIDList.add(tableUUID2);
    kTList.add(kT2);

    List<TableInfo> ybClientTableList = new ArrayList<>();
    ybClientTableList.add(getTableInfoYCQL(tableUUID1, "table_1", "foo"));
    ybClientTableList.add(getTableInfoYCQL(tableUUID2, "table_1", "bar"));
    doReturn(ybClientTableList).when(spyBackupHelper).getTableInfosOrEmpty(any());
    doNothing().when(spyBackupHelper).validateTables(any(), any(), anyString(), any());
    spyBackupHelper.validateBackupRequest(kTList, testUniverse, TableType.YQL_TABLE_TYPE);
  }

  @Test
  public void testValidateBackupRequestYCQLSameKeyspaceInvalid() {
    List<KeyspaceTable> kTList = new ArrayList<>();
    KeyspaceTable kT1 = new KeyspaceTable();
    kT1.keyspace = "foo";
    UUID tableUUID1 = UUID.randomUUID();
    kT1.tableUUIDList = Arrays.asList(tableUUID1);
    kTList.add(kT1);

    KeyspaceTable kT2 = new KeyspaceTable();
    kT2.keyspace = "foo";
    UUID tableUUID2 = UUID.randomUUID();
    kT2.tableUUIDList.add(tableUUID2);
    kTList.add(kT2);
    kT2.tableUUIDList.add(tableUUID1);

    List<TableInfo> ybClientTableList = new ArrayList<>();
    ybClientTableList.add(getTableInfoYCQL(tableUUID1, "table_1", "foo"));
    ybClientTableList.add(getTableInfoYCQL(tableUUID2, "table_2", "foo"));
    doReturn(ybClientTableList).when(spyBackupHelper).getTableInfosOrEmpty(any());
    doNothing().when(spyBackupHelper).validateTables(any(), any(), anyString(), any());

    PlatformServiceException ex =
        assertThrows(
            PlatformServiceException.class,
            () ->
                spyBackupHelper.validateBackupRequest(
                    kTList, testUniverse, TableType.YQL_TABLE_TYPE));
    assertTrue(ex.getMessage().contains("Repeated tables in backup request for keyspace"));
  }

  @Test
  @Parameters({
    "true, YB_CONTROLLER",
    "false, YB_CONTROLLER",
    "true, YB_BACKUP_SCRIPT",
    "false, YB_BACKUP_SCRIPT"
  })
  public void testRestorePreflightResponseWithYCQLBackupObjectExists(
      boolean isKMS, BackupCategory category) {
    Universe testYbcUniverse =
        ModelFactory.createUniverse(
            "test4", UUID.randomUUID(), testCustomer.getId(), CloudType.aws, null, null, true);
    CustomerConfig testStorageConfigS3 =
        ModelFactory.createS3StorageConfig(testCustomer, "test_S3");
    BackupTableParams parentBTableParams = new BackupTableParams();
    parentBTableParams.setUniverseUUID(testYbcUniverse.getUniverseUUID());
    parentBTableParams.customerUuid = testCustomer.getUuid();
    parentBTableParams.storageConfigUUID = testStorageConfigS3.getConfigUUID();

    List<UUID> tableUUIDList = Arrays.asList(UUID.randomUUID(), UUID.randomUUID());
    List<String> tableNameList = Arrays.asList("table_1", "table_2");
    BackupTableParams childBTableParams = new BackupTableParams();
    childBTableParams.tableNameList = tableNameList;
    childBTableParams.tableUUIDList = tableUUIDList;
    childBTableParams.setKeyspace("foo");
    childBTableParams.backupType = TableType.YQL_TABLE_TYPE;
    childBTableParams.storageConfigUUID = testStorageConfigS3.getConfigUUID();

    parentBTableParams.backupList = Arrays.asList(childBTableParams);
    Backup backup =
        Backup.create(testCustomer.getUuid(), parentBTableParams, category, BackupVersion.V2);
    if (isKMS) {
      backup.setHasKMSHistory(true);
      backup.save();
    }

    BackupServiceTaskEnabledFeaturesResponse.Builder eFResponseBuilder =
        BackupServiceTaskEnabledFeaturesResponse.newBuilder();
    eFResponseBuilder.setSelectiveTableRestore(true);
    when(mockYbcManager.getEnabledBackupFeatures(any(UUID.class)))
        .thenReturn(eFResponseBuilder.build());

    RestorePreflightParams preflightParams = new RestorePreflightParams();
    preflightParams.setBackupUUID(backup.getBackupUUID());
    // preflightParams.setBackupLocations(
    //     new HashSet<>(Arrays.asList(backup.getBackupInfo().backupList.get(0).storageLocation)));
    // preflightParams.setStorageConfigUUID(testStorageConfigS3.getConfigUUID());
    preflightParams.setUniverseUUID(testYbcUniverse.getUniverseUUID());

    RestorePreflightResponse preflightResponse =
        spyBackupHelper.restorePreflightWithBackupObject(
            testCustomer.getUuid(), backup, preflightParams);

    PerLocationBackupInfo bInfo =
        preflightResponse.getPerLocationBackupInfoMap().values().iterator().next();
    if (category.equals(BackupCategory.YB_BACKUP_SCRIPT)) {
      assertFalse(bInfo.getIsSelectiveRestoreSupported());
    } else {
      assertTrue(bInfo.getIsSelectiveRestoreSupported());
    }
    assertEquals(backup.getCategory(), preflightResponse.getBackupCategory());
    assertTrue(preflightResponse.getHasKMSHistory().equals(isKMS));
    assertFalse(bInfo.getIsYSQLBackup());
    bInfo.getPerBackupLocationKeyspaceTables().getTableNameList().parallelStream()
        .forEach(t -> assertTrue(tableNameList.contains(t)));
    assertTrue(bInfo.getPerBackupLocationKeyspaceTables().getOriginalKeyspace().equals("foo"));
  }

  @Test
  @Parameters({
    "true, YB_CONTROLLER",
    "false, YB_CONTROLLER",
    "true, YB_BACKUP_SCRIPT",
    "false, YB_BACKUP_SCRIPT"
  })
  public void testRestorePreflightResponseWithYSQLBackupObjectExists(
      boolean isKMS, BackupCategory category) {
    Universe testYbcUniverse =
        ModelFactory.createUniverse(
            "test5", UUID.randomUUID(), testCustomer.getId(), CloudType.aws, null, null, true);
    CustomerConfig testStorageConfigS3 =
        ModelFactory.createS3StorageConfig(testCustomer, "test_S3");
    BackupTableParams parentBTableParams = new BackupTableParams();
    parentBTableParams.setUniverseUUID(testYbcUniverse.getUniverseUUID());
    parentBTableParams.customerUuid = testCustomer.getUuid();
    parentBTableParams.storageConfigUUID = testStorageConfigS3.getConfigUUID();

    BackupTableParams childBTableParams = new BackupTableParams();
    childBTableParams.setKeyspace("foo");
    childBTableParams.backupType = TableType.PGSQL_TABLE_TYPE;
    childBTableParams.storageConfigUUID = testStorageConfigS3.getConfigUUID();

    parentBTableParams.backupList = Arrays.asList(childBTableParams);
    Backup backup =
        Backup.create(testCustomer.getUuid(), parentBTableParams, category, BackupVersion.V2);
    if (isKMS) {
      backup.setHasKMSHistory(true);
      backup.save();
    }

    BackupServiceTaskEnabledFeaturesResponse.Builder eFResponseBuilder =
        BackupServiceTaskEnabledFeaturesResponse.newBuilder();
    eFResponseBuilder.setSelectiveTableRestore(true);
    lenient()
        .when(mockYbcManager.getEnabledBackupFeatures(any(UUID.class)))
        .thenReturn(eFResponseBuilder.build());

    RestorePreflightParams preflightParams = new RestorePreflightParams();
    preflightParams.setBackupUUID(backup.getBackupUUID());
    preflightParams.setUniverseUUID(testYbcUniverse.getUniverseUUID());

    RestorePreflightResponse preflightResponse =
        spyBackupHelper.restorePreflightWithBackupObject(
            testCustomer.getUuid(), backup, preflightParams);

    PerLocationBackupInfo bInfo =
        preflightResponse.getPerLocationBackupInfoMap().values().iterator().next();
    assertFalse(bInfo.getIsSelectiveRestoreSupported());
    assertEquals(backup.getCategory(), preflightResponse.getBackupCategory());
    assertTrue(preflightResponse.getHasKMSHistory().equals(isKMS));
    assertTrue(bInfo.getIsYSQLBackup());
    assertTrue(bInfo.getPerBackupLocationKeyspaceTables().getOriginalKeyspace().equals("foo"));
  }

  @Test
  @Parameters({"true", "false"})
  public void testRestorePreflightRejectsNonFipsBackupIntoFipsUniverse(boolean recorded) {
    CustomerConfig storageConfig = ModelFactory.createS3StorageConfig(testCustomer, "test_S3");
    BackupTableParams parentParams = new BackupTableParams();
    parentParams.setUniverseUUID(testUniverse.getUniverseUUID());
    parentParams.customerUuid = testCustomer.getUuid();
    parentParams.storageConfigUUID = storageConfig.getConfigUUID();
    BackupTableParams childParams = new BackupTableParams();
    childParams.setKeyspace("foo");
    childParams.backupType = TableType.PGSQL_TABLE_TYPE;
    childParams.storageConfigUUID = storageConfig.getConfigUUID();
    parentParams.backupList = Arrays.asList(childParams);
    Backup backup =
        Backup.create(
            testCustomer.getUuid(),
            parentParams,
            BackupCategory.YB_BACKUP_SCRIPT,
            BackupVersion.V2);
    if (!recorded) {
      // A backup taken before the mode was recorded: inferred from the source universe.
      BackupTableParams info = backup.getBackupInfo();
      info.fipsEnabled = null;
      backup.setBackupInfo(info);
      backup.save();
    }
    Universe fipsUniverse = ModelFactory.createUniverse("fips-target", testCustomer.getId());
    Universe.saveDetails(
        fipsUniverse.getUniverseUUID(),
        u -> {
          UniverseDefinitionTaskParams details = u.getUniverseDetails();
          details.fipsEnabled = true;
          u.setUniverseDetails(details);
        });

    RestorePreflightParams preflightParams = new RestorePreflightParams();
    preflightParams.setBackupUUID(backup.getBackupUUID());
    preflightParams.setUniverseUUID(fipsUniverse.getUniverseUUID());
    PlatformServiceException e =
        assertThrows(
            PlatformServiceException.class,
            () ->
                spyBackupHelper.generateRestorePreflightAPIResponse(
                    preflightParams, testCustomer.getUuid()));
    assertTrue(
        e.getMessage(),
        e.getMessage()
            .startsWith(
                "Cannot restore a backup of a universe that is not FIPS-enabled into"
                    + " FIPS-enabled universe 'fips-target'"));
  }

  @Test
  @Parameters({"false, true", "true, false", "true, true", "false, false"})
  public void testRestorePreflightWithoutBackupObjectS3NonYBC(boolean isYSQL, boolean isKMS) {
    CustomerConfig testStorageConfigS3 =
        ModelFactory.createS3StorageConfig(testCustomer, "test_S3");
    String parentDir = "univ-000";
    String suffixDir = "backup-000";
    String backupLocationParent =
        BackupUtil.getPathWithPrefixSuffixJoin(
            ((CustomerConfigStorageData) testStorageConfigS3.getDataObject()).backupLocation,
            parentDir);
    String backupLocationAbsolute =
        BackupUtil.getPathWithPrefixSuffixJoin(backupLocationParent, suffixDir);

    when(mockConfigService.getOrBadRequest(
            eq(testCustomer.getUuid()), eq(testStorageConfigS3.getConfigUUID())))
        .thenCallRealMethod();
    doNothing()
        .when(mockAWSUtil)
        .validateStorageConfigOnDefaultLocationsList(any(), any(), anyBoolean());
    doReturn(false)
        .when(mockAWSUtil)
        .checkFileExists(
            any(),
            argThat(locationSet -> locationSet.contains(backupLocationAbsolute)),
            eq(YbcBackupUtil.YBC_SUCCESS_MARKER_FILE_NAME),
            any(UUID.class),
            anyBoolean());
    doReturn(true)
        .when(mockAWSUtil)
        .checkFileExists(
            any(),
            argThat(locationSet -> locationSet.contains(backupLocationAbsolute)),
            eq(BackupUtil.SNAPSHOT_PB),
            eq(true));

    doReturn(isYSQL ? true : false)
        .when(mockAWSUtil)
        .checkFileExists(
            any(),
            argThat(locationSet -> locationSet.contains(backupLocationAbsolute)),
            eq(BackupUtil.YSQL_DUMP),
            anyBoolean());

    doReturn(isKMS ? true : false)
        .when(mockAWSUtil)
        .checkFileExists(
            any(),
            argThat(locationSet -> locationSet.contains(backupLocationParent)),
            eq(BackupUtil.BACKUP_KEYS_JSON),
            anyBoolean());

    AdvancedRestorePreflightParams preflightParams = new AdvancedRestorePreflightParams();
    preflightParams.setUniverseUUID(testUniverse.getUniverseUUID());
    preflightParams.setStorageConfigUUID(testStorageConfigS3.getConfigUUID());
    preflightParams.setBackupLocations(new HashSet<String>(Arrays.asList(backupLocationAbsolute)));
    when(mockAWSUtil.generateYBBackupRestorePreflightResponseWithoutBackupObject(
            any(AdvancedRestorePreflightParams.class), any(CustomerConfigData.class)))
        .thenCallRealMethod();
    RestorePreflightResponse preflightResponse =
        spyBackupHelper.generateAdvancedRestorePreflightAPIResponse(
            preflightParams, testCustomer.getUuid());

    assertEquals(preflightResponse.getHasKMSHistory(), isKMS);
    PerLocationBackupInfo bInfo =
        preflightResponse.getPerLocationBackupInfoMap().values().iterator().next();
    assertEquals(bInfo.getIsYSQLBackup(), isYSQL);
    assertFalse(bInfo.getIsSelectiveRestoreSupported());
    assertTrue(preflightResponse.getBackupCategory().equals(BackupCategory.YB_BACKUP_SCRIPT));
  }

  @Test
  @Parameters({"false, true", "true, false", "true, true", "false, false"})
  public void testRestorePreflightWithoutBackupObjectNFSNonYBC(boolean isYSQL, boolean isKMS) {
    CustomerConfig testStorageConfigNFS =
        ModelFactory.createNfsStorageConfig(testCustomer, "test_NFS");
    String parentDir = "univ-000";
    String suffixDir = "backup-000";
    String backupLocationParent =
        BackupUtil.getPathWithPrefixSuffixJoin(
            ((CustomerConfigStorageData) testStorageConfigNFS.getDataObject()).backupLocation,
            parentDir);
    String backupLocationAbsolute =
        BackupUtil.getPathWithPrefixSuffixJoin(backupLocationParent, suffixDir);

    when(mockConfigService.getOrBadRequest(
            eq(testCustomer.getUuid()), eq(testStorageConfigNFS.getConfigUUID())))
        .thenCallRealMethod();
    doNothing()
        .when(mockNfsUtil)
        .validateStorageConfigOnDefaultLocationsList(any(), any(), anyBoolean());
    doReturn(false)
        .when(mockNfsUtil)
        .checkFileExists(
            any(),
            argThat(locationSet -> locationSet.contains(backupLocationAbsolute)),
            eq(YbcBackupUtil.YBC_SUCCESS_MARKER_FILE_NAME),
            any(UUID.class),
            anyBoolean());

    Map<String, Boolean> bulkCheckResultMap = new HashMap<>();
    bulkCheckResultMap.put(
        BackupUtil.getPathWithPrefixSuffixJoin(backupLocationAbsolute, BackupUtil.SNAPSHOT_PB),
        true);
    bulkCheckResultMap.put(
        BackupUtil.getPathWithPrefixSuffixJoin(backupLocationAbsolute, BackupUtil.YSQL_DUMP),
        isYSQL ? true : false);
    bulkCheckResultMap.put(
        BackupUtil.getPathWithPrefixSuffixJoin(backupLocationParent, BackupUtil.BACKUP_KEYS_JSON),
        isKMS ? true : false);
    doReturn(bulkCheckResultMap)
        .when(mockNfsUtil)
        .bulkCheckFilesExistWithAbsoluteLocations(
            any(Universe.class),
            argThat(locationList -> locationList.containsAll(bulkCheckResultMap.keySet())));

    AdvancedRestorePreflightParams preflightParams = new AdvancedRestorePreflightParams();
    preflightParams.setUniverseUUID(testUniverse.getUniverseUUID());
    preflightParams.setStorageConfigUUID(testStorageConfigNFS.getConfigUUID());
    preflightParams.setBackupLocations(new HashSet<String>(Arrays.asList(backupLocationAbsolute)));
    when(mockNfsUtil.generateYBBackupRestorePreflightResponseWithoutBackupObject(
            any(AdvancedRestorePreflightParams.class), any(CustomerConfigData.class)))
        .thenCallRealMethod();
    when(mockNfsUtil.generateYBBackupRestorePreflightResponseWithoutBackupObject(
            any(AdvancedRestorePreflightParams.class)))
        .thenCallRealMethod();
    RestorePreflightResponse preflightResponse =
        spyBackupHelper.generateAdvancedRestorePreflightAPIResponse(
            preflightParams, testCustomer.getUuid());

    assertEquals(preflightResponse.getHasKMSHistory(), isKMS);
    PerLocationBackupInfo bInfo =
        preflightResponse.getPerLocationBackupInfoMap().values().iterator().next();
    assertEquals(bInfo.getIsYSQLBackup(), isYSQL);
    assertFalse(bInfo.getIsSelectiveRestoreSupported());
    assertTrue(preflightResponse.getBackupCategory().equals(BackupCategory.YB_BACKUP_SCRIPT));
  }

  @Test
  @Parameters({
    "backup/ybc_success_file_with_index_tables.json, true, false",
    "backup/ybc_success_file_with_index_tables.json, true, true",
    "backup/ybc_success_file_with_index_tables.json, false, true",
    "backup/ybc_success_file_with_index_tables.json, false, false"
  })
  public void testRestorePreflightWithoutBackupObjectYBCWithYCQLIndexTables(
      String successFilePath, boolean selectiveRestoreYbcResponse, boolean filterIndexes) {
    CustomerConfig testStorageConfigS3 =
        ModelFactory.createS3StorageConfig(testCustomer, "test_S3");
    String suffixDir = "univ-000/backup-000";
    String backupLocation =
        BackupUtil.getPathWithPrefixSuffixJoin(
            ((CustomerConfigStorageData) testStorageConfigS3.getDataObject()).backupLocation,
            suffixDir);
    AdvancedRestorePreflightParams preflightParams = new AdvancedRestorePreflightParams();
    preflightParams.setBackupLocations(new HashSet<>(Arrays.asList(backupLocation)));
    preflightParams.setUniverseUUID(testUniverse.getUniverseUUID());
    preflightParams.setStorageConfigUUID(testStorageConfigS3.getConfigUUID());
    String successStr = TestUtils.readResource(successFilePath);

    when(mockAWSUtil.createDsmCloudStoreSpec(anyString(), any(CustomerConfigData.class), any()))
        .thenReturn(CloudStoreSpec.getDefaultInstance());
    when(mockYbcManager.downloadSuccessMarker(any(), any(UUID.class), anyString()))
        .thenReturn(successStr);
    when(mockYbcManager.getEnabledBackupFeatures(any(UUID.class)))
        .thenReturn(
            BackupServiceTaskEnabledFeaturesResponse.newBuilder()
                .setSelectiveTableRestore(selectiveRestoreYbcResponse)
                .build());
    doNothing()
        .when(spyBackupHelper)
        .validateStorageConfigForSuccessMarkerDownloadOnUniverse(any(), any(), any());
    RestorePreflightResponse preflightResponse =
        spyBackupHelper.generateYBCRestorePreflightResponseWithoutBackupObject(
            preflightParams, testStorageConfigS3, filterIndexes, testUniverse);

    List<String> expectedNonIndexTables =
        Arrays.asList("batch_ts_metrics_raw", "cassandrasecondaryindex");
    String indexTable = "cassandrasecondaryindexbyvalue";
    String parentTable = expectedNonIndexTables.get(1);
    PerLocationBackupInfo bInfo =
        preflightResponse.getPerLocationBackupInfoMap().values().iterator().next();
    assertTrue(preflightResponse.getBackupCategory().equals(BackupCategory.YB_CONTROLLER));
    // This ybc success file resource has KMS history.
    assertTrue(preflightResponse.getHasKMSHistory());
    assertTrue(
        bInfo
            .getPerBackupLocationKeyspaceTables()
            .getTableNameList()
            .containsAll(expectedNonIndexTables));
    if (!filterIndexes) {
      assertTrue(
          MapUtils.isNotEmpty(
              bInfo.getPerBackupLocationKeyspaceTables().getTablesWithIndexesMap()));
      assertTrue(
          bInfo
              .getPerBackupLocationKeyspaceTables()
              .getTablesWithIndexesMap()
              .get(parentTable)
              .contains(indexTable));
    } else {
      assertFalse(
          MapUtils.isNotEmpty(
              bInfo.getPerBackupLocationKeyspaceTables().getTablesWithIndexesMap()));
    }
    assertEquals(bInfo.getIsSelectiveRestoreSupported(), selectiveRestoreYbcResponse);
  }

  @Test(expected = Test.None.class)
  public void testValidateMapToRestoreWithUniverseNonRedisYBC_NoOverwriteYCQL() {
    Map<TableType, Map<String, Set<String>>> restoreMap = new HashMap<>();
    restoreMap.put(TableType.YQL_TABLE_TYPE, new HashMap<String, Set<String>>());
    String keyspace_1 = "foo";
    Set<String> tableNameSet_1 = new HashSet<>(Arrays.asList("t1", "t2", "t3", "t4"));
    restoreMap.get(TableType.YQL_TABLE_TYPE).put(keyspace_1, tableNameSet_1);

    // Case 1: YCQL table with same name exists but in different keyspace
    TableInfo t1 = getTableInfoYCQL(UUID.randomUUID(), "t1", "bar");
    List<TableInfo> ybClientTableList = new ArrayList<>();
    ybClientTableList.add(t1);
    doReturn(ybClientTableList).when(spyBackupHelper).getTableInfosOrEmpty(any());
    spyBackupHelper.validateMapToRestoreWithUniverseNonRedisYBC(
        testUniverse.getUniverseUUID(), restoreMap);

    // Case 2: YSQL table with same keyspace and table name exists
    TableInfo t2 = getTableInfoYSQL(UUID.randomUUID(), "t1", "foo");
    ybClientTableList.clear();
    ybClientTableList.add(t2);
    doReturn(ybClientTableList).when(spyBackupHelper).getTableInfosOrEmpty(any());
    spyBackupHelper.validateMapToRestoreWithUniverseNonRedisYBC(
        testUniverse.getUniverseUUID(), restoreMap);

    // Case 3: YCQL table with different name in the same keyspace
    TableInfo t3 = getTableInfoYCQL(UUID.randomUUID(), "t1", "bar");
    ybClientTableList.clear();
    ybClientTableList.add(t3);
    doReturn(ybClientTableList).when(spyBackupHelper).getTableInfosOrEmpty(any());
    spyBackupHelper.validateMapToRestoreWithUniverseNonRedisYBC(
        testUniverse.getUniverseUUID(), restoreMap);
  }

  @Test(expected = Test.None.class)
  public void testValidateMapToRestoreWithUniverseNonRedisYBC_NoOverwriteYSQL() {
    Map<TableType, Map<String, Set<String>>> restoreMap = new HashMap<>();
    restoreMap.put(TableType.PGSQL_TABLE_TYPE, new HashMap<String, Set<String>>());
    String keyspace_1 = "foo";
    restoreMap.get(TableType.PGSQL_TABLE_TYPE).put(keyspace_1, null);

    // Case 1: YSQL table with same name exists but in different keyspace
    TableInfo t1 = getTableInfoYSQL(UUID.randomUUID(), "t1", "bar");
    List<TableInfo> ybClientTableList = new ArrayList<>();
    ybClientTableList.add(t1);
    doReturn(ybClientTableList).when(spyBackupHelper).getTableInfosOrEmpty(any());
    spyBackupHelper.validateMapToRestoreWithUniverseNonRedisYBC(
        testUniverse.getUniverseUUID(), restoreMap);
  }

  @Test
  public void testValidateMapToRestoreWithUniverseNonRedisYBC_OverwriteYCQL() {
    Map<TableType, Map<String, Set<String>>> restoreMap = new HashMap<>();
    restoreMap.put(TableType.YQL_TABLE_TYPE, new HashMap<String, Set<String>>());
    String keyspace_1 = "foo";
    Set<String> tableNameSet_1 = new HashSet<>(Arrays.asList("t1", "t2", "t3", "t4"));
    restoreMap.get(TableType.YQL_TABLE_TYPE).put(keyspace_1, tableNameSet_1);

    // Case 1: YCQL table with same name exists but in same keyspace
    TableInfo t1 = getTableInfoYCQL(UUID.randomUUID(), "t1", "foo");
    List<TableInfo> ybClientTableList = new ArrayList<>();
    ybClientTableList.add(t1);
    doReturn(ybClientTableList).when(spyBackupHelper).getTableInfosOrEmpty(any());
    PlatformServiceException ex =
        assertThrows(
            PlatformServiceException.class,
            () ->
                spyBackupHelper.validateMapToRestoreWithUniverseNonRedisYBC(
                    testUniverse.getUniverseUUID(), restoreMap));
    assertTrue(
        ex.getMessage().equals("Restore attempting overwrite for table t1 on keyspace foo."));
  }

  @Test
  public void testValidateMapToRestoreWithUniverseNonRedisYBC_OverwriteYSQL() {
    Map<TableType, Map<String, Set<String>>> restoreMap = new HashMap<>();
    restoreMap.put(TableType.PGSQL_TABLE_TYPE, new HashMap<String, Set<String>>());
    String keyspace_1 = "foo";
    restoreMap.get(TableType.PGSQL_TABLE_TYPE).put(keyspace_1, null);

    // Case 1: YSQL same name keyspace with tables exists.
    TableInfo t1 = getTableInfoYSQL(UUID.randomUUID(), "t1", "foo");
    List<TableInfo> ybClientTableList = new ArrayList<>();
    ybClientTableList.add(t1);
    doReturn(ybClientTableList).when(spyBackupHelper).getTableInfosOrEmpty(any());
    PlatformServiceException ex =
        assertThrows(
            PlatformServiceException.class,
            () ->
                spyBackupHelper.validateMapToRestoreWithUniverseNonRedisYBC(
                    testUniverse.getUniverseUUID(), restoreMap));
    assertTrue(ex.getMessage().equals("Restore attempting overwrite on YSQL keyspace foo."));
  }

  @Test(expected = Test.None.class)
  @Parameters({"backup/ybc_success_file_without_regions.json"})
  public void testValidateStorageConfigForYbcRestoreTaskSuccess(String successFilePath) {
    String successStr = TestUtils.readResource(successFilePath);
    YbcBackupResponse successMarker = YbcBackupUtil.parseYbcBackupResponse(successStr);
    when(mockRuntimeConfGetter.getConfForScope(
            eq(testUniverse), eq(UniverseConfKeys.skipConfigBasedPreflightValidation)))
        .thenReturn(false);
    CustomerConfig storageConfig_S3 = ModelFactory.createS3StorageConfig(testCustomer, "TEST-1");
    when(mockConfigService.getOrBadRequest(any(), any())).thenCallRealMethod();
    when(mockAWSUtil.getRegionLocationsMap(any())).thenCallRealMethod();
    spyBackupHelper.validateStorageConfigForYbcRestoreTask(
        storageConfig_S3.getConfigUUID(),
        testCustomer.getUuid(),
        testUniverse.getUniverseUUID(),
        List.of(successMarker));
  }

  @Test
  @Parameters({"backup/ybc_success_file_with_regions.json"})
  // The success file contains a multi-region backup which should fail with default config.
  public void testValidateStorageConfigForYbcRestoreTaskFail(String successFilePath) {
    String successStr = TestUtils.readResource(successFilePath);
    YbcBackupResponse successMarker = YbcBackupUtil.parseYbcBackupResponse(successStr);
    when(mockRuntimeConfGetter.getConfForScope(
            eq(testUniverse), eq(UniverseConfKeys.skipConfigBasedPreflightValidation)))
        .thenReturn(false);
    CustomerConfig storageConfig_S3 = ModelFactory.createS3StorageConfig(testCustomer, "TEST-1");
    when(mockConfigService.getOrBadRequest(any(), any())).thenCallRealMethod();
    when(mockAWSUtil.getRegionLocationsMap(any())).thenCallRealMethod();
    PlatformServiceException ex =
        assertThrows(
            PlatformServiceException.class,
            () ->
                spyBackupHelper.validateStorageConfigForYbcRestoreTask(
                    storageConfig_S3.getConfigUUID(),
                    testCustomer.getUuid(),
                    testUniverse.getUniverseUUID(),
                    List.of(successMarker)));
    assertTrue(ex.getMessage().contains("Storage config does not contain region"));
  }

  @Test
  @Parameters({"true", "false"})
  public void testValidateStorageConfigImmutableStorageOnInbuiltYbcK8s(
      boolean immutableStorageSupported) {
    // k8s universe using YBDB in-built YBC.
    Universe k8sUniverse =
        ModelFactory.createUniverse(
            "k8s-immutable-" + immutableStorageSupported,
            UUID.randomUUID(),
            testCustomer.getId(),
            CloudType.kubernetes,
            null /* placementInfo */,
            null /* rootCA */,
            true /* enableYbc */);
    k8sUniverse =
        Universe.saveDetails(
            k8sUniverse.getUniverseUUID(),
            universe ->
                universe
                    .getUniverseDetails()
                    .getPrimaryCluster()
                    .userIntent
                    .setUseYbdbInbuiltYbc(true));
    final Universe universe = k8sUniverse;

    CustomerConfig storageConfig =
        ModelFactory.createS3StorageConfig(testCustomer, "TEST-IMMUT-" + immutableStorageSupported);

    when(mockRuntimeConfGetter.getConfForScope(
            any(Universe.class), eq(UniverseConfKeys.skipConfigBasedPreflightValidation)))
        .thenReturn(false);
    when(mockAWSUtil.isImmutableStorageEnabled(any())).thenReturn(true);
    when(mockYbcManager.getEnabledBackupFeatures(any(UUID.class)))
        .thenReturn(
            BackupServiceTaskEnabledFeaturesResponse.newBuilder()
                .setImmutableStorage(immutableStorageSupported)
                .build());

    if (immutableStorageSupported) {
      // YBC supports immutable storage -> precheck passes (no exception).
      spyBackupHelper.validateStorageConfigForBackupOnUniverse(storageConfig, universe);
    } else {
      // YBC does not support immutable storage -> precheck rejects the request.
      PlatformServiceException ex =
          assertThrows(
              PlatformServiceException.class,
              () ->
                  spyBackupHelper.validateStorageConfigForBackupOnUniverse(
                      storageConfig, universe));
      assertTrue(ex.getMessage().contains("Immutable storage is not supported"));
    }
  }

  @Test
  @Parameters({"true", "false"})
  public void testGetSkipPreflightValidationRuntimeValue(boolean value) {
    when(mockRuntimeConfGetter.getConfForScope(
            eq(testUniverse), eq(UniverseConfKeys.skipConfigBasedPreflightValidation)))
        .thenReturn(value);
    assertEquals(value, spyBackupHelper.isSkipConfigBasedPreflightValidation(testUniverse));
  }

  private Backup createYCQLMultiKeyspaceBackup() {
    CustomerConfig testStorageConfigS3 =
        ModelFactory.createS3StorageConfig(testCustomer, "test_S3");
    BackupTableParams parentBTableParams = new BackupTableParams();
    parentBTableParams.setUniverseUUID(testUniverse.getUniverseUUID());
    parentBTableParams.customerUuid = testCustomer.getUuid();
    parentBTableParams.storageConfigUUID = testStorageConfigS3.getConfigUUID();

    List<UUID> tableUUIDList =
        Arrays.asList(UUID.randomUUID(), UUID.randomUUID(), UUID.randomUUID(), UUID.randomUUID());
    List<String> tableNameList = Arrays.asList("table_1", "table_2", "table_3", "table_4");

    BackupTableParams childBTableParams_1 = new BackupTableParams();
    childBTableParams_1.tableNameList = tableNameList.subList(0, 2);
    childBTableParams_1.tableUUIDList = tableUUIDList.subList(0, 2);
    childBTableParams_1.setKeyspace("foo");
    childBTableParams_1.backupType = TableType.YQL_TABLE_TYPE;
    childBTableParams_1.storageConfigUUID = testStorageConfigS3.getConfigUUID();

    BackupTableParams childBTableParams_2 = new BackupTableParams();
    childBTableParams_2.tableNameList = tableNameList.subList(2, 3);
    childBTableParams_2.tableUUIDList = tableUUIDList.subList(2, 3);
    childBTableParams_2.setKeyspace("foo");
    childBTableParams_2.backupType = TableType.YQL_TABLE_TYPE;
    childBTableParams_2.storageConfigUUID = testStorageConfigS3.getConfigUUID();

    BackupTableParams childBTableParams_3 = new BackupTableParams();
    childBTableParams_3.tableNameList = new ArrayList<>(tableNameList);
    childBTableParams_3.tableUUIDList = new ArrayList<>(tableUUIDList);
    childBTableParams_3.setKeyspace("bar");
    childBTableParams_3.backupType = TableType.YQL_TABLE_TYPE;
    childBTableParams_3.storageConfigUUID = testStorageConfigS3.getConfigUUID();

    parentBTableParams.backupList =
        Arrays.asList(childBTableParams_1, childBTableParams_2, childBTableParams_3);
    return Backup.create(
        testCustomer.getUuid(), parentBTableParams, BackupCategory.YB_CONTROLLER, BackupVersion.V2);
  }

  @Test
  public void testGetBackupLocationKeyspaceTablesMapRestoreEverything() {
    Backup backup = createYCQLMultiKeyspaceBackup();
    Map<String, PerBackupLocationKeyspaceTables> response =
        spyBackupHelper.getBackupLocationKeyspaceTablesMap(null, 0L, backup);
    // assert we get back everything
    assertEquals(3, response.size());
  }

  @Test
  public void testGetBackupLocationKeyspaceTablesMapRestorePartialBothKeyspace() {
    Backup backup = createYCQLMultiKeyspaceBackup();
    KeyspaceTables kT1 = new KeyspaceTables(Set.of("table_1", "table_2", "table_3"), "foo");
    KeyspaceTables kT2 = new KeyspaceTables(null, "bar");
    List<KeyspaceTables> keyspaceTablesList = Arrays.asList(kT1, kT2);
    Map<String, PerBackupLocationKeyspaceTables> response =
        spyBackupHelper.getBackupLocationKeyspaceTablesMap(keyspaceTablesList, 0L, backup);
    // assert we get back what is required
    assertEquals(3, response.size());
    AtomicInteger fooKeyspaceCount = new AtomicInteger(0);
    AtomicInteger barKeyspaceCount = new AtomicInteger(0);
    response.forEach(
        (location, keyspaceTables) -> {
          if (keyspaceTables.getOriginalKeyspace().equals("foo")) {
            fooKeyspaceCount.incrementAndGet();
            if (keyspaceTables.getTableNameList().contains("table_1")) {
              assertEquals(2, keyspaceTables.getTableNameList().size());
              assertTrue(keyspaceTables.getTableNameList().contains("table_1"));
              assertTrue(keyspaceTables.getTableNameList().contains("table_2"));
            } else if (keyspaceTables.getTableNameList().contains("table_3")) {
              assertEquals(1, keyspaceTables.getTableNameList().size());
              assertTrue(keyspaceTables.getTableNameList().contains("table_3"));
            }
          } else if (keyspaceTables.getOriginalKeyspace().equals("bar")) {
            barKeyspaceCount.incrementAndGet();
            assertEquals(4, keyspaceTables.getTableNameList().size());
          }
        });
    assertEquals(2, fooKeyspaceCount.get());
    assertEquals(1, barKeyspaceCount.get());
  }

  @Test
  public void testGetBackupLocationKeyspaceTablesMapRestorePartialOneKeyspace() {
    Backup backup = createYCQLMultiKeyspaceBackup();
    KeyspaceTables kT1 = new KeyspaceTables(Set.of("table_1", "table_2", "table_3"), "foo");
    List<KeyspaceTables> keyspaceTablesList = Arrays.asList(kT1);
    Map<String, PerBackupLocationKeyspaceTables> response =
        spyBackupHelper.getBackupLocationKeyspaceTablesMap(keyspaceTablesList, 0L, backup);
    // assert we get back what is required
    assertEquals(2, response.size());
    AtomicInteger fooKeyspaceCount = new AtomicInteger(0);
    AtomicInteger barKeyspaceCount = new AtomicInteger(0);
    response.forEach(
        (location, keyspaceTables) -> {
          if (keyspaceTables.getOriginalKeyspace().equals("foo")) {
            fooKeyspaceCount.incrementAndGet();
            if (keyspaceTables.getTableNameList().contains("table_1")) {
              assertEquals(2, keyspaceTables.getTableNameList().size());
              assertTrue(keyspaceTables.getTableNameList().contains("table_1"));
              assertTrue(keyspaceTables.getTableNameList().contains("table_2"));
            } else if (keyspaceTables.getTableNameList().contains("table_3")) {
              assertEquals(1, keyspaceTables.getTableNameList().size());
              assertTrue(keyspaceTables.getTableNameList().contains("table_3"));
            }
          } else if (keyspaceTables.getOriginalKeyspace().equals("bar")) {
            barKeyspaceCount.incrementAndGet();
          }
        });
    assertEquals(2, fooKeyspaceCount.get());
    assertEquals(0, barKeyspaceCount.get());
  }

  @Test
  public void testGetBackupLocationKeyspaceTablesMapRestoreKeyspaceDoesNotExistFail() {
    Backup backup = createYCQLMultiKeyspaceBackup();
    KeyspaceTables kT1 = new KeyspaceTables(Set.of("table_1", "table_2", "table_3"), "foo");
    KeyspaceTables kT2 = new KeyspaceTables(null, "fail");
    List<KeyspaceTables> keyspaceTablesList = Arrays.asList(kT1, kT2);
    PlatformServiceException ex =
        assertThrows(
            PlatformServiceException.class,
            () ->
                spyBackupHelper.getBackupLocationKeyspaceTablesMap(keyspaceTablesList, 0L, backup));
    assertEquals("Keyspace fail not found in backup", ex.getMessage());
  }

  @Test
  public void testGetBackupLocationKeyspaceTablesMapRestoreTableDoesNotExistFail() {
    Backup backup = createYCQLMultiKeyspaceBackup();
    KeyspaceTables kT1 = new KeyspaceTables(Set.of("table_1", "table_2", "table_3"), "foo");
    KeyspaceTables kT2 = new KeyspaceTables(Set.of("table_2", "table_5"), "bar");
    List<KeyspaceTables> keyspaceTablesList = Arrays.asList(kT1, kT2);
    PlatformServiceException ex =
        assertThrows(
            PlatformServiceException.class,
            () ->
                spyBackupHelper.getBackupLocationKeyspaceTablesMap(keyspaceTablesList, 0L, backup));
    assertEquals("Keyspace bar all tables cannot be restored", ex.getMessage());
  }

  @Test
  public void testValidateRestorableKeyspaceTablesAgainstBackupTablesNotExist() {
    Backup backup = createYCQLMultiKeyspaceBackup();
    KeyspaceTables kT1 = new KeyspaceTables(Set.of("table_1", "table_2", "table_3"), "foo");
    KeyspaceTables kT2 = new KeyspaceTables(Set.of("table_2", "table_5"), "bar");
    List<KeyspaceTables> keyspaceTablesList = Arrays.asList(kT1, kT2);
    RestoreItemsValidationParams params =
        new RestoreItemsValidationParams(backup.getBackupUUID(), 0L, keyspaceTablesList);
    Pair<Boolean, List<KeyspaceTables>> nonRestorableItems =
        spyBackupHelper.validateRestorableKeyspaceTablesAgainstBackup(
            testCustomer.getUuid(), params);
    assertFalse(nonRestorableItems.getFirst());
    assertEquals(1, nonRestorableItems.getSecond().size());
    assertEquals(nonRestorableItems.getSecond().get(0).getKeyspace(), "bar");
    assertEquals(nonRestorableItems.getSecond().get(0).getTableNames(), Set.of("table_5"));
  }

  @Test
  public void testValidateRestorableKeyspaceTablesAgainstBackupKeyspaceNotExist_WithTables() {
    Backup backup = createYCQLMultiKeyspaceBackup();
    KeyspaceTables kT1 = new KeyspaceTables(Set.of("table_1", "table_2", "table_3"), "foo");
    KeyspaceTables kT2 = new KeyspaceTables(Set.of("table_2", "table_5"), "fail");
    List<KeyspaceTables> keyspaceTablesList = Arrays.asList(kT1, kT2);
    RestoreItemsValidationParams params =
        new RestoreItemsValidationParams(backup.getBackupUUID(), 0L, keyspaceTablesList);
    Pair<Boolean, List<KeyspaceTables>> nonRestorableItems =
        spyBackupHelper.validateRestorableKeyspaceTablesAgainstBackup(
            testCustomer.getUuid(), params);
    assertFalse(nonRestorableItems.getFirst());
    assertEquals(1, nonRestorableItems.getSecond().size());
    assertEquals(nonRestorableItems.getSecond().get(0).getKeyspace(), "fail");
    assertEquals(
        nonRestorableItems.getSecond().get(0).getTableNames(), Set.of("table_2", "table_5"));
  }

  @Test
  public void testValidateRestorableKeyspaceTablesAgainstBackupKeyspaceNotExist_WithoutTables() {
    Backup backup = createYCQLMultiKeyspaceBackup();
    KeyspaceTables kT1 = new KeyspaceTables(Set.of("table_1", "table_2", "table_3"), "foo");
    KeyspaceTables kT2 = new KeyspaceTables(null, "fail");
    List<KeyspaceTables> keyspaceTablesList = Arrays.asList(kT1, kT2);
    RestoreItemsValidationParams params =
        new RestoreItemsValidationParams(backup.getBackupUUID(), 0L, keyspaceTablesList);
    Pair<Boolean, List<KeyspaceTables>> nonRestorableItems =
        spyBackupHelper.validateRestorableKeyspaceTablesAgainstBackup(
            testCustomer.getUuid(), params);
    assertFalse(nonRestorableItems.getFirst());
    assertEquals(1, nonRestorableItems.getSecond().size());
    assertEquals(nonRestorableItems.getSecond().get(0).getKeyspace(), "fail");
    assertEquals(0, nonRestorableItems.getSecond().get(0).getTableNames().size());
  }

  @Test
  public void testValidateRestorableKeyspaceTablesAgainstBackupKeyspacePartialSuccess() {
    Backup backup = createYCQLMultiKeyspaceBackup();
    KeyspaceTables kT1 = new KeyspaceTables(Set.of("table_1", "table_2", "table_3"), "foo");
    KeyspaceTables kT2 = new KeyspaceTables(Set.of("table_2", "table_3"), "bar");
    List<KeyspaceTables> keyspaceTablesList = Arrays.asList(kT1, kT2);
    RestoreItemsValidationParams params =
        new RestoreItemsValidationParams(backup.getBackupUUID(), 0L, keyspaceTablesList);
    Pair<Boolean, List<KeyspaceTables>> nonRestorableItems =
        spyBackupHelper.validateRestorableKeyspaceTablesAgainstBackup(
            testCustomer.getUuid(), params);
    assertTrue(nonRestorableItems.getFirst());
    assertEquals(0, nonRestorableItems.getSecond().size());
  }

  @Test
  public void testValidateRestorableKeyspaceTablesAgainstBackupKeyspaceAllTablesSuccess() {
    Backup backup = createYCQLMultiKeyspaceBackup();
    KeyspaceTables kT1 = new KeyspaceTables(Set.of("table_1", "table_2", "table_3"), "foo");
    KeyspaceTables kT2 = new KeyspaceTables(null, "bar");
    List<KeyspaceTables> keyspaceTablesList = Arrays.asList(kT1, kT2);
    RestoreItemsValidationParams params =
        new RestoreItemsValidationParams(backup.getBackupUUID(), 0L, keyspaceTablesList);
    Pair<Boolean, List<KeyspaceTables>> nonRestorableItems =
        spyBackupHelper.validateRestorableKeyspaceTablesAgainstBackup(
            testCustomer.getUuid(), params);
    assertTrue(nonRestorableItems.getFirst());
    assertEquals(0, nonRestorableItems.getSecond().size());
  }

  @Test
  public void testRestoreWhenUpgradeInMonitoringPhase() {
    Backup backup = createYCQLMultiKeyspaceBackup();
    RestoreBackupParams restoreBackupParams = new RestoreBackupParams();
    restoreBackupParams.storageConfigUUID = backup.getStorageConfigUUID();
    restoreBackupParams.setUniverseUUID(testUniverse.getUniverseUUID());
    restoreBackupParams.actionType = ActionType.RESTORE;
    BackupStorageInfo storageInfo = new BackupStorageInfo();
    storageInfo.storageLocation = backup.getBackupInfo().storageLocation;
    storageInfo.keyspace = backup.getBackupInfo().getKeyspace();
    restoreBackupParams.backupStorageInfoList = Arrays.asList(storageInfo);
    testUniverse =
        Universe.saveDetails(
            testUniverse.getUniverseUUID(),
            universe -> {
              universe.getUniverseDetails().getPrimaryCluster().userIntent.ybSoftwareVersion =
                  "2025.1.0.0-b1";
              universe.getUniverseDetails().prevYBSoftwareConfig = new PrevYBSoftwareConfig();
              universe.getUniverseDetails().softwareUpgradeState = SoftwareUpgradeState.PreFinalize;
              universe
                  .getUniverseDetails()
                  .prevYBSoftwareConfig
                  .setSoftwareVersion("2024.2.3.0-b1");
            });
    PlatformServiceException ex =
        assertThrows(
            PlatformServiceException.class,
            () -> {
              spyBackupHelper.createRestoreTask(testCustomer.getUuid(), restoreBackupParams);
            });
    assertEquals("Cannot restore backup while software upgrade is in progress", ex.getMessage());
  }

  public void testCreateBackupTaskChecksFail() {
    Map<String, String> config = new HashMap<>();
    config.put(Universe.TAKE_BACKUPS, "false");
    BackupRequestParams params = new BackupRequestParams();

    // Test 1: TakeBackups is disabled
    params.setUniverseUUID(testUniverse.getUniverseUUID());
    testUniverse.updateConfig(config);
    assertThrows(
        PlatformServiceException.class,
        () -> spyBackupHelper.createBackupTask(testCustomer.getUuid(), params));

    // Test 2: UpdateInProgress is true
    config.put(Universe.TAKE_BACKUPS, "true");
    testUniverse.getUniverseDetails().updateInProgress = true;
    testUniverse.updateConfig(config);
    assertThrows(
        PlatformServiceException.class,
        () -> spyBackupHelper.createBackupTask(testCustomer.getUuid(), params));

    // Test 3: ParallelDBBackups is <= 0
    testUniverse.getUniverseDetails().updateInProgress = false;
    params.parallelDBBackups = -1;
    assertThrows(
        PlatformServiceException.class,
        () -> spyBackupHelper.createBackupTask(testCustomer.getUuid(), params));

    // Test 4: Expired backup
    params.parallelDBBackups = 1;
    params.timeBeforeDelete = 1L;
    params.expiryTimeUnit = null;
    assertThrows(
        PlatformServiceException.class,
        () -> spyBackupHelper.createBackupTask(testCustomer.getUuid(), params));

    // Test 5: StorageConfig Provided
    params.expiryTimeUnit = TimeUnit.DAYS;
    params.storageConfigUUID = null;
    assertThrows(
        PlatformServiceException.class,
        () -> spyBackupHelper.createBackupTask(testCustomer.getUuid(), params));

    // Test 6: StorageConfig active
    CustomerConfig testStorageConfig =
        ModelFactory.createS3StorageConfig(testCustomer, "test_S3_1");
    when(mockConfigService.getOrBadRequest(
            testCustomer.getUuid(), testStorageConfig.getConfigUUID()))
        .thenReturn(testStorageConfig);
    testStorageConfig.setState(ConfigState.QueuedForDeletion);
    params.storageConfigUUID = testStorageConfig.getConfigUUID();
    assertThrows(
        PlatformServiceException.class,
        () -> spyBackupHelper.createBackupTask(testCustomer.getUuid(), params));
  }

  // Call 'createBackupTask' and return the BackupRequestParams that are used to create the task.
  private BackupRequestParams runCreateBackupTaskSuccessTest(
      BackupRequestParams params, String storageConfName) {
    when(mockRuntimeConfGetter.getConfForScope(
            eq(testUniverse), eq(UniverseConfKeys.skipConfigBasedPreflightValidation)))
        .thenReturn(false);
    ArgumentCaptor<BackupRequestParams> paramsCaptor =
        ArgumentCaptor.forClass(BackupRequestParams.class);
    when(mockCommissioner.submit(eq(TaskType.CreateBackup), paramsCaptor.capture()))
        .thenReturn(UUID.randomUUID());
    CustomerConfig testStorageConfig =
        ModelFactory.createS3StorageConfig(testCustomer, storageConfName);
    when(mockConfigService.getOrBadRequest(
            testCustomer.getUuid(), testStorageConfig.getConfigUUID()))
        .thenReturn(testStorageConfig);
    testStorageConfig.setState(ConfigState.Active);
    params.storageConfigUUID = testStorageConfig.getConfigUUID();
    try (MockedStatic<CustomerTask> customerTask = Mockito.mockStatic(CustomerTask.class)) {
      customerTask
          .when(() -> CustomerTask.create(any(), any(), any(), any(), any(), any()))
          .thenReturn(null);
      spyBackupHelper.createBackupTask(testCustomer.getUuid(), params);
    }
    BackupRequestParams foundParams = paramsCaptor.getValue();
    return foundParams;
  }

  @Test
  public void testCreateRestoreTaskErrorManagementAllFalse() {
    RestoreBackupParams params = new RestoreBackupParams();
    params.backupStorageInfoList = new ArrayList<>();
    params.setUniverseUUID(testUniverse.getUniverseUUID());
    CustomerConfig testStorageConfig =
        ModelFactory.createS3StorageConfig(testCustomer, "restore_error_management_1");
    params.storageConfigUUID = testStorageConfig.getConfigUUID();
    when(mockConfigService.getOrBadRequest(
            testCustomer.getUuid(), testStorageConfig.getConfigUUID()))
        .thenReturn(testStorageConfig);
    RestoreBackupParams.BackupStorageInfo storageInfo_1 =
        new RestoreBackupParams.BackupStorageInfo();
    storageInfo_1.setIgnoreErrors(false);
    // storageInfo_1.setErrorIfRolesExists(false);
    // storageInfo_1.setErrorIfTablespacesExists(false);
    storageInfo_1.keyspace = "foo";
    params.backupStorageInfoList.add(storageInfo_1);
    RestoreBackupParams.BackupStorageInfo storageInfo_2 =
        new RestoreBackupParams.BackupStorageInfo();
    storageInfo_2.setIgnoreErrors(false);
    // storageInfo_2.setErrorIfRolesExists(false);
    // storageInfo_2.setErrorIfTablespacesExists(false);
    storageInfo_2.keyspace = "bar";
    params.backupStorageInfoList.add(storageInfo_2);

    when(mockRuntimeConfGetter.getConfForScope(
            eq(testUniverse), eq(UniverseConfKeys.ignoreRestoreErrors)))
        .thenReturn(false);
    when(mockRuntimeConfGetter.getConfForScope(
            eq(testUniverse), eq(UniverseConfKeys.revertToPreRolesBehaviour)))
        .thenReturn(false);
    // when(mockRuntimeConfGetter.getConfForScope(
    //         eq(testUniverse), eq(UniverseConfKeys.errorIfRolesExists)))
    //     .thenReturn(false);
    // when(mockRuntimeConfGetter.getConfForScope(
    //         eq(testUniverse), eq(UniverseConfKeys.errorIfTablespacesExists)))
    //     .thenReturn(false);

    RestoreBackupParams foundParams = runCreateRestoreTaskSuccessTest(params);
    for (RestoreBackupParams.BackupStorageInfo storageInfo : params.backupStorageInfoList) {
      assertFalse(storageInfo.getIgnoreErrors());
      //   assertFalse(storageInfo.getErrorIfRolesExists());
      //   assertFalse(storageInfo.getErrorIfTablespacesExists());
    }
  }

  @Test
  public void testCreateRestoreTaskErrorManagementRuntimeOverwrite() {
    RestoreBackupParams params = new RestoreBackupParams();
    params.backupStorageInfoList = new ArrayList<>();
    params.setUniverseUUID(testUniverse.getUniverseUUID());
    CustomerConfig testStorageConfig =
        ModelFactory.createS3StorageConfig(testCustomer, "restore_runtime_overwrite_1");
    params.storageConfigUUID = testStorageConfig.getConfigUUID();
    when(mockConfigService.getOrBadRequest(
            testCustomer.getUuid(), testStorageConfig.getConfigUUID()))
        .thenReturn(testStorageConfig);
    RestoreBackupParams.BackupStorageInfo storageInfo_1 =
        new RestoreBackupParams.BackupStorageInfo();
    storageInfo_1.setIgnoreErrors(false);
    // storageInfo_1.setErrorIfRolesExists(false);
    // storageInfo_1.setErrorIfTablespacesExists(false);
    storageInfo_1.keyspace = "foo";
    params.backupStorageInfoList.add(storageInfo_1);
    RestoreBackupParams.BackupStorageInfo storageInfo_2 =
        new RestoreBackupParams.BackupStorageInfo();
    storageInfo_2.setIgnoreErrors(false);
    // storageInfo_2.setErrorIfRolesExists(false);
    // storageInfo_2.setErrorIfTablespacesExists(false);
    storageInfo_2.keyspace = "bar";
    params.backupStorageInfoList.add(storageInfo_2);

    when(mockRuntimeConfGetter.getConfForScope(
            eq(testUniverse), eq(UniverseConfKeys.ignoreRestoreErrors)))
        .thenReturn(true);
    when(mockRuntimeConfGetter.getConfForScope(
            eq(testUniverse), eq(UniverseConfKeys.revertToPreRolesBehaviour)))
        .thenReturn(false);
    // when(mockRuntimeConfGetter.getConfForScope(
    //         eq(testUniverse), eq(UniverseConfKeys.errorIfRolesExists)))
    //     .thenReturn(true);
    // when(mockRuntimeConfGetter.getConfForScope(
    //         eq(testUniverse), eq(UniverseConfKeys.errorIfTablespacesExists)))
    //     .thenReturn(true);

    RestoreBackupParams foundParams = runCreateRestoreTaskSuccessTest(params);
    for (RestoreBackupParams.BackupStorageInfo storageInfo : params.backupStorageInfoList) {
      assertTrue(storageInfo.getIgnoreErrors());
      //   assertTrue(storageInfo.getErrorIfRolesExists());
      //   assertTrue(storageInfo.getErrorIfTablespacesExists());
    }
  }

  @Test
  public void testCreateRestoreTaskErrorManagementApiOverwrite() {
    RestoreBackupParams params = new RestoreBackupParams();
    params.backupStorageInfoList = new ArrayList<>();
    params.setUniverseUUID(testUniverse.getUniverseUUID());
    CustomerConfig testStorageConfig =
        ModelFactory.createS3StorageConfig(testCustomer, "restore_api_overwrite_1");
    params.storageConfigUUID = testStorageConfig.getConfigUUID();
    when(mockConfigService.getOrBadRequest(
            testCustomer.getUuid(), testStorageConfig.getConfigUUID()))
        .thenReturn(testStorageConfig);
    RestoreBackupParams.BackupStorageInfo storageInfo_1 =
        new RestoreBackupParams.BackupStorageInfo();
    storageInfo_1.setIgnoreErrors(true);
    // storageInfo_1.setErrorIfRolesExists(true);
    // storageInfo_1.setErrorIfTablespacesExists(true);
    storageInfo_1.keyspace = "foo";
    params.backupStorageInfoList.add(storageInfo_1);
    RestoreBackupParams.BackupStorageInfo storageInfo_2 =
        new RestoreBackupParams.BackupStorageInfo();
    storageInfo_2.setIgnoreErrors(true);
    // storageInfo_2.setErrorIfRolesExists(true);
    // storageInfo_2.setErrorIfTablespacesExists(true);
    storageInfo_2.keyspace = "bar";
    params.backupStorageInfoList.add(storageInfo_2);

    when(mockRuntimeConfGetter.getConfForScope(
            eq(testUniverse), eq(UniverseConfKeys.ignoreRestoreErrors)))
        .thenReturn(false);
    when(mockRuntimeConfGetter.getConfForScope(
            eq(testUniverse), eq(UniverseConfKeys.revertToPreRolesBehaviour)))
        .thenReturn(false);
    // when(mockRuntimeConfGetter.getConfForScope(
    //         eq(testUniverse), eq(UniverseConfKeys.errorIfRolesExists)))
    //     .thenReturn(false);
    // when(mockRuntimeConfGetter.getConfForScope(
    //         eq(testUniverse), eq(UniverseConfKeys.errorIfTablespacesExists)))
    //     .thenReturn(false);

    RestoreBackupParams foundParams = runCreateRestoreTaskSuccessTest(params);
    for (RestoreBackupParams.BackupStorageInfo storageInfo : params.backupStorageInfoList) {
      assertTrue(storageInfo.getIgnoreErrors());
      //   assertTrue(storageInfo.getErrorIfRolesExists());
      //   assertTrue(storageInfo.getErrorIfTablespacesExists());
    }
  }

  @Test
  public void testCreateRestoreTaskRevertPreRolesBehaviourTrue() {
    RestoreBackupParams params = new RestoreBackupParams();
    params.backupStorageInfoList = new ArrayList<>();
    params.setUniverseUUID(testUniverse.getUniverseUUID());
    CustomerConfig testStorageConfig =
        ModelFactory.createS3StorageConfig(testCustomer, "restore_api_overwrite_1");
    params.storageConfigUUID = testStorageConfig.getConfigUUID();
    when(mockConfigService.getOrBadRequest(
            testCustomer.getUuid(), testStorageConfig.getConfigUUID()))
        .thenReturn(testStorageConfig);
    RestoreBackupParams.BackupStorageInfo storageInfo_1 =
        new RestoreBackupParams.BackupStorageInfo();
    storageInfo_1.setIgnoreErrors(true);
    // storageInfo_1.setErrorIfRolesExists(true);
    // storageInfo_1.setErrorIfTablespacesExists(true);
    storageInfo_1.setRevertToPreRolesBehaviour(false);
    storageInfo_1.keyspace = "foo";
    params.backupStorageInfoList.add(storageInfo_1);
    RestoreBackupParams.BackupStorageInfo storageInfo_2 =
        new RestoreBackupParams.BackupStorageInfo();
    storageInfo_2.setIgnoreErrors(true);
    // storageInfo_2.setErrorIfRolesExists(true);
    // storageInfo_2.setErrorIfTablespacesExists(true);
    storageInfo_2.setRevertToPreRolesBehaviour(false);
    storageInfo_2.keyspace = "bar";
    params.backupStorageInfoList.add(storageInfo_2);

    when(mockRuntimeConfGetter.getConfForScope(
            eq(testUniverse), eq(UniverseConfKeys.ignoreRestoreErrors)))
        .thenReturn(false);
    // when(mockRuntimeConfGetter.getConfForScope(
    //         eq(testUniverse), eq(UniverseConfKeys.errorIfRolesExists)))
    //     .thenReturn(false);
    // when(mockRuntimeConfGetter.getConfForScope(
    //         eq(testUniverse), eq(UniverseConfKeys.errorIfTablespacesExists)))
    //     .thenReturn(false);
    when(mockRuntimeConfGetter.getConfForScope(
            eq(testUniverse), eq(UniverseConfKeys.revertToPreRolesBehaviour)))
        .thenReturn(false);

    UniverseDefinitionTaskParams details = testUniverse.getUniverseDetails();
    details.getPrimaryCluster().userIntent.ybSoftwareVersion = "2.25.1.0-b123";
    testUniverse.setUniverseDetails(details);
    testUniverse.save();

    RestoreBackupParams foundParams = runCreateRestoreTaskSuccessTest(params);
    for (RestoreBackupParams.BackupStorageInfo storageInfo : params.backupStorageInfoList) {
      assertTrue(storageInfo.getIgnoreErrors());
      //   assertTrue(storageInfo.getErrorIfRolesExists());
      //   assertTrue(storageInfo.getErrorIfTablespacesExists());
      assertFalse(storageInfo.getRevertToPreRolesBehaviour());
    }
  }

  private RestoreBackupParams runCreateRestoreTaskSuccessTest(RestoreBackupParams params) {
    when(mockRuntimeConfGetter.getConfForScope(
            eq(testUniverse), eq(UniverseConfKeys.skipConfigBasedPreflightValidation)))
        .thenReturn(false);
    ArgumentCaptor<RestoreBackupParams> paramsCaptor =
        ArgumentCaptor.forClass(RestoreBackupParams.class);
    when(mockCommissioner.submit(eq(TaskType.RestoreBackup), paramsCaptor.capture()))
        .thenReturn(UUID.randomUUID());
    try (MockedStatic<CustomerTask> customerTask = Mockito.mockStatic(CustomerTask.class)) {
      customerTask
          .when(() -> CustomerTask.create(any(), any(), any(), any(), any(), any()))
          .thenReturn(null);
      spyBackupHelper.createRestoreTask(testCustomer.getUuid(), params);
    }
    RestoreBackupParams foundParams = paramsCaptor.getValue();
    return foundParams;
  }

  // ---------------------------------------------------------------------------------------------
  // YBA-side federation gate. These four cases are the four supported deployments: the flag says
  // whether YBA ITSELF must federate to reach the bucket, which depends on the cloud YBA runs on,
  // not on the clouds its DB nodes run on. Getting this wrong is silent until a delete fails, so
  // each combination is pinned here.
  // ---------------------------------------------------------------------------------------------

  private CrossCloudFederationTarget stubTarget(CloudType targetCloud) {
    CrossCloudFederationTarget target = new CrossCloudFederationTarget();
    target.targetCloud = targetCloud;
    target.audience = "//iam.googleapis.com/projects/1/test-audience";
    target.roleArn = "arn:aws:iam::123456789012:role/yb-fed";
    doReturn(target)
        .when(spyBackupHelper)
        .resolveCrossCloudFederationTarget(any(), eq(targetCloud));
    return target;
  }

  /**
   * YBA on GCP -> GCS: same cloud, native identity. Stamping would force an AWS-IMDS credential.
   */
  @Test
  public void testGcsConfigIsNotStampedWhenYbaDoesNotNeedFederation() {
    stubTarget(CloudType.gcp);
    CustomerConfigStorageGCSData gcsData = new CustomerConfigStorageGCSData();
    gcsData.useGcpIam = true;
    gcsData.useCrossCloudFederation = false;

    spyBackupHelper.applyCrossCloudFederationAudience(gcsData, testUniverse);

    assertNull(gcsData.crossCloudFederationAudience);
  }

  /** YBA on AWS -> GCS: cross-cloud, YBA federates with its own AWS identity. */
  @Test
  public void testGcsConfigIsStampedWhenYbaNeedsFederation() {
    CrossCloudFederationTarget target = stubTarget(CloudType.gcp);
    CustomerConfigStorageGCSData gcsData = new CustomerConfigStorageGCSData();
    gcsData.useGcpIam = true;
    gcsData.useCrossCloudFederation = true;

    spyBackupHelper.applyCrossCloudFederationAudience(gcsData, testUniverse);

    assertEquals(target.audience, gcsData.crossCloudFederationAudience);
  }

  /** YBA on AWS -> S3: same cloud, native instance profile. */
  @Test
  public void testS3ConfigIsNotStampedWhenYbaDoesNotNeedFederation() {
    stubTarget(CloudType.aws);
    CustomerConfigStorageS3Data s3Data = new CustomerConfigStorageS3Data();
    s3Data.useCrossCloudFederation = false;

    spyBackupHelper.applyCrossCloudFederationAudience(s3Data, testUniverse);

    assertNull(s3Data.crossCloudFederationAudience);
    assertNull(s3Data.crossCloudFederationRoleArn);
  }

  /** YBA on GCP -> S3: cross-cloud, AssumeRoleWithWebIdentity from YBA's GCE identity. */
  @Test
  public void testS3ConfigIsStampedWhenYbaNeedsFederation() {
    CrossCloudFederationTarget target = stubTarget(CloudType.aws);
    CustomerConfigStorageS3Data s3Data = new CustomerConfigStorageS3Data();
    s3Data.useCrossCloudFederation = true;

    spyBackupHelper.applyCrossCloudFederationAudience(s3Data, testUniverse);

    assertEquals(target.audience, s3Data.crossCloudFederationAudience);
    assertEquals(target.roleArn, s3Data.crossCloudFederationRoleArn);
  }

  /** YBA's credential is AWS-based, so an OCI provider's (OIDC) gcp audience is never offered. */
  @Test
  public void testYbaIgnoresTheGcpEntryOfAnOciProvider() {
    hostCloud(CloudType.aws);
    federatedAwsProvider(CrossCloudFederationTarget.of(CloudType.gcp, GCS_AUDIENCE, null));
    Provider oci = ModelFactory.ociProvider(testCustomer);
    OCICloudInfo info = CloudInfoInterface.get(oci);
    info.enableFederatedIam = true;
    info.ociIdentityDomainUrl = "https://idcs-abc123.identity.oraclecloud.com";
    info.crossCloudFederationTargets =
        List.of(CrossCloudFederationTarget.of(CloudType.gcp, GCS_AUDIENCE + "-oci", null));
    oci.save();
    // Not among the entries the customer's providers must agree on...
    CustomerConfigStorageGCSData gcsData = federatedGcs();
    assertTrue(spyBackupHelper.applyYbaFederatedIdentity(gcsData, testCustomer.getUuid(), null));
    assertEquals(GCS_AUDIENCE, gcsData.crossCloudFederationAudience);
    // ...nor offered for a universe on it, while an AWS provider's still is.
    assertNull(gcpTargetOfferedToYba(oci));
    Provider aws = Provider.get(testCustomer.getUuid(), "fed-aws", CloudType.aws);
    assertEquals(GCS_AUDIENCE, gcpTargetOfferedToYba(aws).audience);
  }

  private CrossCloudFederationTarget gcpTargetOfferedToYba(Provider provider) {
    Universe.saveDetails(
        testUniverse.getUniverseUUID(),
        u -> {
          UniverseDefinitionTaskParams.UserIntent intent =
              u.getUniverseDetails().getPrimaryCluster().userIntent;
          intent.provider = provider.getUuid().toString();
          intent.setFederationConfigured(true);
        });
    return spyBackupHelper.resolveCrossCloudFederationTarget(
        Universe.getOrBadRequest(testUniverse.getUniverseUUID()), CloudType.gcp);
  }

  // ---------------------------------------------------------------------------------------------
  // Fail-fast when the nodes need cross-cloud federation that is not configured on the universe.
  // ---------------------------------------------------------------------------------------------

  /** A universe with live nodes, on a provider that federates to GCP when asked to. */
  private Universe universeOnFederatingProvider(
      CloudType providerCloud, boolean providerFederates) {
    Universe universe =
        ModelFactory.createUniverse("fed-not-configured", testCustomer.getId(), providerCloud);
    universe = Universe.saveDetails(universe.getUniverseUUID(), ApiUtils.mockUniverseUpdater());
    Provider provider =
        Provider.getOrBadRequest(
            UUID.fromString(universe.getUniverseDetails().getPrimaryCluster().userIntent.provider));
    if (providerFederates) {
      federateToGcp(provider);
    }
    when(mockRuntimeConfGetter.getConfForScope(
            any(Universe.class), eq(UniverseConfKeys.skipConfigBasedPreflightValidation)))
        .thenReturn(false);
    when(mockStorageUtilFactory.getStorageUtil(eq("GCS"))).thenReturn(mockGCPUtil);
    return universe;
  }

  /** Gives an on-prem or AWS provider a federation target for GCP. */
  private static void federateToGcp(Provider provider) {
    CrossCloudFederationTarget target = new CrossCloudFederationTarget();
    target.targetCloud = CloudType.gcp;
    target.audience = "//iam.googleapis.com/projects/1/test-audience";
    if (provider.getCloudCode() == CloudType.onprem) {
      OnPremCloudInfo info = CloudInfoInterface.get(provider);
      info.enableFederatedIam = true;
      info.crossCloudFederationTargets = Collections.singletonList(target);
    } else {
      AWSCloudInfo info = CloudInfoInterface.get(provider);
      info.enableFederatedIam = true;
      info.crossCloudFederationTargets = Collections.singletonList(target);
    }
    provider.save();
  }

  private CustomerConfig gcsIamConfig() {
    return CustomerConfig.createWithFormData(
        testCustomer.getUuid(),
        Json.parse(
            "{\"configName\": \"gcs-iam\", \"name\": \"GCS\", \"type\": \"STORAGE\","
                + " \"data\": {\"BACKUP_LOCATION\": \"gs://foo\", \"USE_GCP_IAM\": true}}"));
  }

  @Test
  public void testBackupPrecheckFailsFastWhenFederationIsNotConfigured() {
    Universe universe = universeOnFederatingProvider(CloudType.aws, true);
    CustomerConfig config = gcsIamConfig();

    PlatformServiceException e =
        assertThrows(
            PlatformServiceException.class,
            () -> spyBackupHelper.validateStorageConfigForBackupOnUniverse(config, universe));

    assertTrue(e.getMessage(), e.getMessage().contains("not enabled on this universe"));
    assertTrue(e.getMessage(), e.getMessage().contains("/cross-cloud-federation"));
    // Rejected before any node is asked to reach the bucket.
    Mockito.verify(mockYbcManager, Mockito.never())
        .validateCloudConfigIgnoreIfYbcUnavailable(any(), any(), any());
  }

  @Test
  public void testBackupPrecheckPassesOnceFederationIsConfigured() {
    Universe universe =
        Universe.saveDetails(
            universeOnFederatingProvider(CloudType.aws, true).getUniverseUUID(),
            u ->
                u.getUniverseDetails()
                    .getPrimaryCluster()
                    .userIntent
                    .setFederationConfigured(true));

    spyBackupHelper.validateStorageConfigForBackupOnUniverse(gcsIamConfig(), universe);
  }

  @Test
  public void testBackupPrecheckIgnoresProviderWithoutFederation() {
    Universe universe = universeOnFederatingProvider(CloudType.aws, false);

    spyBackupHelper.validateStorageConfigForBackupOnUniverse(gcsIamConfig(), universe);
  }

  /**
   * An on-prem node's cloud is unknown until federation is configured on it, so it is probed: only
   * a node on the other cloud fails the precheck. One on the bucket's own cloud reaches it
   * natively, and one the probe cannot place as a cloud VM is left to the YBC check. Only an AWS or
   * GCP answer is recorded, so the next precheck probes the others again.
   */
  @Test
  @Parameters({"gcp, false", "aws, true", "onprem, false", "unknown, false"})
  public void testBackupPrecheckProbesOnPremNodes(String probedCloud, boolean rejected) {
    Universe universe = universeOnFederatingProvider(CloudType.onprem, true);
    CloudType probed = "unknown".equals(probedCloud) ? null : CloudType.valueOf(probedCloud);
    when(mockNodeCloudDetector.detect(any(), any(), any())).thenReturn(probed);
    CustomerConfig config = gcsIamConfig();

    if (rejected) {
      PlatformServiceException e =
          assertThrows(
              PlatformServiceException.class,
              () -> spyBackupHelper.validateStorageConfigForBackupOnUniverse(config, universe));
      assertTrue(e.getMessage(), e.getMessage().contains("runs on aws"));
      return;
    }
    spyBackupHelper.validateStorageConfigForBackupOnUniverse(config, universe);

    String recorded = probed == CloudType.gcp ? probedCloud : null;
    Universe reloaded = Universe.getOrBadRequest(universe.getUniverseUUID());
    for (NodeDetails node : reloaded.getRunningTserversInPrimaryCluster()) {
      assertEquals(recorded, node.cloudInfo.physicalCloud);
    }
    spyBackupHelper.validateStorageConfigForBackupOnUniverse(config, reloaded);
    int tservers = reloaded.getRunningTserversInPrimaryCluster().size();
    Mockito.verify(mockNodeCloudDetector, Mockito.times(recorded != null ? tservers : 2 * tservers))
        .detect(any(), any(), any());
  }

  /**
   * A recorded onprem, as ManageCloudFederation records any answer, may come from a cloud VM whose
   * metadata service was only slow, so the node is probed again.
   */
  @Test
  public void testBackupPrecheckProbesAgainOverRecordedOnPrem() {
    Universe universe =
        Universe.saveDetails(
            universeOnFederatingProvider(CloudType.onprem, true).getUniverseUUID(),
            u -> u.getNodes().forEach(n -> n.cloudInfo.physicalCloud = CloudType.onprem.name()));
    when(mockNodeCloudDetector.detect(any(), any(), any())).thenReturn(CloudType.aws);
    CustomerConfig config = gcsIamConfig();

    PlatformServiceException e =
        assertThrows(
            PlatformServiceException.class,
            () -> spyBackupHelper.validateStorageConfigForBackupOnUniverse(config, universe));
    assertTrue(e.getMessage(), e.getMessage().contains("runs on aws"));
  }

  @Test
  public void testGetYbcSuccessMarkerErrorNamesLocationAndReason() {
    CustomerConfig config = ModelFactory.createS3StorageConfig(testCustomer, "test_S3_no_marker");
    String location = "s3://foo/univ-000/backup-000";
    when(mockAWSUtil.createDsmCloudStoreSpec(anyString(), any(CustomerConfigData.class), any()))
        .thenReturn(CloudStoreSpec.getDefaultInstance());
    when(mockYbcManager.downloadSuccessMarker(any(), any(UUID.class), anyString()))
        .thenThrow(new RuntimeException("Failed to download success marker, failure status: X"));

    RuntimeException e =
        assertThrows(
            RuntimeException.class,
            () ->
                spyBackupHelper.getYbcSuccessMarker(
                    config, Collections.singleton(location), testUniverse.getUniverseUUID()));
    assertEquals(
        "Fetching success marker failed: Unable to download success marker for backup location "
            + location
            + ": Failed to download success marker, failure status: X",
        e.getMessage());
  }

  /** The task executor records an abort only when the exception it gets is a cancellation. */
  @Test
  public void testGetYbcSuccessMarkerRethrowsAbort() {
    CustomerConfig config = ModelFactory.createS3StorageConfig(testCustomer, "test_S3_abort");
    CancellationException abort = new CancellationException("Success marker download aborted");
    when(mockAWSUtil.createDsmCloudStoreSpec(anyString(), any(CustomerConfigData.class), any()))
        .thenReturn(CloudStoreSpec.getDefaultInstance());
    when(mockYbcManager.downloadSuccessMarker(any(), any(UUID.class), anyString()))
        .thenThrow(abort);

    CancellationException e =
        assertThrows(
            CancellationException.class,
            () ->
                spyBackupHelper.getYbcSuccessMarker(
                    config,
                    Collections.singleton("s3://foo/univ-000/backup-000"),
                    testUniverse.getUniverseUUID()));
    assertEquals(abort, e);
  }

  @Test
  public void testGetYbcSuccessMarkerParseErrorGivesReason() {
    CustomerConfig config = ModelFactory.createS3StorageConfig(testCustomer, "test_S3_bad_marker");
    when(mockAWSUtil.createDsmCloudStoreSpec(anyString(), any(CustomerConfigData.class), any()))
        .thenReturn(CloudStoreSpec.getDefaultInstance());
    when(mockYbcManager.downloadSuccessMarker(any(), any(UUID.class), anyString()))
        .thenReturn("not json");

    RuntimeException e =
        assertThrows(
            RuntimeException.class,
            () ->
                spyBackupHelper.getYbcSuccessMarker(
                    config,
                    Collections.singleton("s3://foo/univ-000/backup-000"),
                    testUniverse.getUniverseUUID()));
    assertTrue(
        e.getMessage(),
        e.getMessage()
            .startsWith(
                "Parse error for success marker files: Error parsing success marker string."));
    assertTrue(e.getCause() instanceof PlatformServiceException);
  }

  @Test
  public void testCheckFileExistsOnBackupLocationErrorGivesReason() {
    CustomerConfig config = ModelFactory.createS3StorageConfig(testCustomer, "test_S3_no_access");
    // AWSUtil wraps the storage client's error under fixed text.
    RuntimeException wrapped =
        new RuntimeException(
            "Error checking files on locations", new RuntimeException("Connection reset"));
    when(mockAWSUtil.checkFileExists(any(), any(), anyString(), any(UUID.class), anyBoolean()))
        .thenThrow(wrapped);

    RuntimeException e =
        assertThrows(
            RuntimeException.class,
            () ->
                spyBackupHelper.checkFileExistsOnBackupLocation(
                    config,
                    Collections.singleton("s3://foo/univ-000/backup-000"),
                    testUniverse.getUniverseUUID(),
                    YbcBackupUtil.YBC_SUCCESS_MARKER_FILE_NAME,
                    true));
    assertEquals(
        "Checking file existence on storage location failed: Error checking files on locations:"
            + " Connection reset",
        e.getMessage());
    assertEquals(wrapped, e.getCause());
  }

  @Test
  public void testCheckFileExistsOnBackupLocationOciErrorIsShortened() {
    CustomerConfig config = ModelFactory.createS3StorageConfig(testCustomer, "test_S3_oci_error");
    // OCIUtil wraps the SDK error under fixed text, and the SDK error's own message carries a
    // timestamp, client version and request URL.
    RuntimeException wrapped =
        new RuntimeException(
            "Error checking files on OCI locations",
            new BmcException(503, "ServiceUnavailable", "Busy.", "req-id"));
    when(mockAWSUtil.checkFileExists(any(), any(), anyString(), any(UUID.class), anyBoolean()))
        .thenThrow(wrapped);

    RuntimeException e =
        assertThrows(
            RuntimeException.class,
            () ->
                spyBackupHelper.checkFileExistsOnBackupLocation(
                    config,
                    Collections.singleton("s3://foo/univ-000/backup-000"),
                    testUniverse.getUniverseUUID(),
                    YbcBackupUtil.YBC_SUCCESS_MARKER_FILE_NAME,
                    true));
    assertEquals(
        "Checking file existence on storage location failed: Error checking files on OCI"
            + " locations: OCI request failed: Busy. (503 ServiceUnavailable). OCI request ID:"
            + " req-id",
        e.getMessage());
  }

  @Test
  public void testCheckFileExistsOnBackupLocationClientErrorUsedAsIs() {
    CustomerConfig config = ModelFactory.createS3StorageConfig(testCustomer, "test_S3_gcs_error");
    // GCPUtil rethrows the client's StorageException as is. The HTTP error under it repeats the
    // reason with the request and response.
    StorageException clientError =
        new StorageException(
            403,
            "Caller does not have storage.objects.list access",
            new RuntimeException("403 Forbidden\nGET https://storage.example.com/b/bucket/o"));
    when(mockAWSUtil.checkFileExists(any(), any(), anyString(), any(UUID.class), anyBoolean()))
        .thenThrow(clientError);

    RuntimeException e =
        assertThrows(
            RuntimeException.class,
            () ->
                spyBackupHelper.checkFileExistsOnBackupLocation(
                    config,
                    Collections.singleton("s3://foo/univ-000/backup-000"),
                    testUniverse.getUniverseUUID(),
                    YbcBackupUtil.YBC_SUCCESS_MARKER_FILE_NAME,
                    true));
    assertEquals(
        "Checking file existence on storage location failed: Caller does not have"
            + " storage.objects.list access",
        e.getMessage());
  }

  @Test
  public void testCheckFileExistsOnBackupLocationErrorWithoutMessage() {
    CustomerConfig config = ModelFactory.createS3StorageConfig(testCustomer, "test_S3_no_message");
    when(mockAWSUtil.checkFileExists(any(), any(), anyString(), any(UUID.class), anyBoolean()))
        .thenThrow(new IllegalStateException());

    RuntimeException e =
        assertThrows(
            RuntimeException.class,
            () ->
                spyBackupHelper.checkFileExistsOnBackupLocation(
                    config,
                    Collections.singleton("s3://foo/univ-000/backup-000"),
                    testUniverse.getUniverseUUID(),
                    YbcBackupUtil.YBC_SUCCESS_MARKER_FILE_NAME,
                    true));
    assertEquals(
        "Checking file existence on storage location failed: IllegalStateException",
        e.getMessage());
  }

  /**
   * The restore preflight API fetches the success markers on a request thread, so its precheck uses
   * only a recorded cloud and does not probe nodes.
   */
  @Test
  public void testSuccessMarkerPrecheckDoesNotProbeNodes() {
    Universe universe = universeOnFederatingProvider(CloudType.onprem, true);
    CustomerConfig config = gcsIamConfig();

    spyBackupHelper.getYbcSuccessMarker(config, Collections.emptySet(), universe.getUniverseUUID());
    Mockito.verify(mockNodeCloudDetector, Mockito.never()).detect(any(), any(), any());

    Universe.saveDetails(
        universe.getUniverseUUID(),
        u -> u.getNodes().forEach(n -> n.cloudInfo.physicalCloud = CloudType.aws.name()));
    PlatformServiceException e =
        assertThrows(
            PlatformServiceException.class,
            () ->
                spyBackupHelper.getYbcSuccessMarker(
                    config, Collections.emptySet(), universe.getUniverseUUID()));
    assertTrue(e.getMessage(), e.getMessage().contains("runs on aws"));
    Mockito.verify(mockNodeCloudDetector, Mockito.never()).detect(any(), any(), any());
  }

  /**
   * A restore reaches the bucket from the tservers of every cluster, so a read replica's node needs
   * federation too. A backup uses only the primary cluster's, so a read replica does not stop it.
   */
  @Test
  public void testReadReplicaNodesAreCheckedOnlyForRestore() {
    Universe universe = universeOnFederatingProvider(CloudType.onprem, true);
    UniverseDefinitionTaskParams.UserIntent rrIntent =
        universe.getUniverseDetails().getPrimaryCluster().userIntent.clone();
    rrIntent.numNodes = 1;
    Universe withRr =
        Universe.saveDetails(
            universe.getUniverseUUID(),
            ApiUtils.mockUniverseUpdaterWithReadReplica(rrIntent, null /* placementInfo */));
    UUID rrUuid = withRr.getUniverseDetails().getReadOnlyClusters().get(0).uuid;
    // The primary cluster's nodes run on the bucket's cloud, the read replica's node on AWS.
    Universe recorded =
        Universe.saveDetails(
            universe.getUniverseUUID(),
            u ->
                u.getNodes()
                    .forEach(
                        n ->
                            n.cloudInfo.physicalCloud =
                                (rrUuid.equals(n.placementUuid) ? CloudType.aws : CloudType.gcp)
                                    .name()));
    CustomerConfig config = gcsIamConfig();

    spyBackupHelper.validateStorageConfigForBackupOnUniverse(config, recorded);

    PlatformServiceException e =
        assertThrows(
            PlatformServiceException.class,
            () ->
                spyBackupHelper.getYbcSuccessMarker(
                    config, Collections.emptySet(), recorded.getUniverseUUID()));
    assertTrue(e.getMessage(), e.getMessage().contains("runs on aws"));
  }

  /**
   * With federation enabled on the universe, the tasks that configure it on nodes go by the primary
   * cluster's flag for every cluster and do not set a read replica's own, so a read replica whose
   * flag is false does not fail the restore precheck.
   */
  @Test
  public void testRestorePrecheckTrustsTheUniverseFlagForReadReplicas() {
    Universe universe = universeOnFederatingProvider(CloudType.onprem, true);
    UniverseDefinitionTaskParams.UserIntent rrIntent =
        universe.getUniverseDetails().getPrimaryCluster().userIntent.clone();
    rrIntent.numNodes = 1;
    Universe.saveDetails(
        universe.getUniverseUUID(),
        ApiUtils.mockUniverseUpdaterWithReadReplica(rrIntent, null /* placementInfo */));
    // Federation is configured on the primary cluster only, and every node runs on AWS.
    Universe.saveDetails(
        universe.getUniverseUUID(),
        u -> {
          u.getUniverseDetails().getPrimaryCluster().userIntent.setFederationConfigured(true);
          u.getNodes().forEach(n -> n.cloudInfo.physicalCloud = CloudType.aws.name());
        });

    spyBackupHelper.getYbcSuccessMarker(
        gcsIamConfig(), Collections.emptySet(), universe.getUniverseUUID());
  }

  /**
   * The enable API refuses a universe whose primary cluster's provider has no federation targets,
   * so a read replica on a provider that federates is not flagged: the message would point to an
   * API call that fails.
   */
  @Test
  public void testRestorePrecheckSkipsUniverseWhosePrimaryProviderDoesNotFederate() {
    Universe universe = universeOnFederatingProvider(CloudType.onprem, false);
    Provider rrProvider = ModelFactory.newProvider(testCustomer, CloudType.onprem, "rr-provider");
    federateToGcp(rrProvider);
    UniverseDefinitionTaskParams.UserIntent rrIntent =
        universe.getUniverseDetails().getPrimaryCluster().userIntent.clone();
    rrIntent.numNodes = 1;
    rrIntent.provider = rrProvider.getUuid().toString();
    Universe withRr =
        Universe.saveDetails(
            universe.getUniverseUUID(),
            ApiUtils.mockUniverseUpdaterWithReadReplica(rrIntent, null /* placementInfo */));
    UUID rrUuid = withRr.getUniverseDetails().getReadOnlyClusters().get(0).uuid;
    // Only the read replica's node is on the other cloud.
    Universe.saveDetails(
        universe.getUniverseUUID(),
        u ->
            u.getNodes()
                .forEach(
                    n ->
                        n.cloudInfo.physicalCloud =
                            (rrUuid.equals(n.placementUuid) ? CloudType.aws : CloudType.gcp)
                                .name()));

    spyBackupHelper.getYbcSuccessMarker(
        gcsIamConfig(), Collections.emptySet(), universe.getUniverseUUID());
  }

  /** YBA on AWS -> S3 with federation on: the nodes may federate, YBA uses its native identity. */
  @Test
  public void testS3ConfigIsNotStampedWhenYbaRunsOnAws() {
    stubTarget(CloudType.aws);
    hostCloud(CloudType.aws);
    CustomerConfigStorageS3Data s3Data = new CustomerConfigStorageS3Data();
    s3Data.useCrossCloudFederation = true;

    spyBackupHelper.applyCrossCloudFederationAudience(s3Data, testUniverse);

    assertNull(s3Data.crossCloudFederationAudience);
    assertNull(s3Data.crossCloudFederationRoleArn);
  }

  /** YBA on GCP -> GCS with federation on: YBA keeps its native GCP identity. */
  @Test
  public void testGcsConfigIsNotStampedWhenYbaRunsOnGcp() {
    stubTarget(CloudType.gcp);
    hostCloud(CloudType.gcp);
    CustomerConfigStorageGCSData gcsData = new CustomerConfigStorageGCSData();
    gcsData.useGcpIam = true;
    gcsData.useCrossCloudFederation = true;

    spyBackupHelper.applyCrossCloudFederationAudience(gcsData, testUniverse);

    assertNull(gcsData.crossCloudFederationAudience);
  }

  /** Deleting from a bucket on YBA's own cloud ignores the federation snapshot on the backup. */
  @Test
  public void testS3SnapshotIsNotStampedWhenYbaRunsOnAws() {
    hostCloud(CloudType.aws);
    CustomerConfigStorageS3Data s3Data = new CustomerConfigStorageS3Data();
    s3Data.useCrossCloudFederation = true;
    spyBackupHelper.applyCrossCloudFederationFromBackup(
        s3Data, backupWithSnapshot("audience", "arn:aws:iam::123456789012:role/r"));

    assertNull(s3Data.crossCloudFederationAudience);
    assertNull(s3Data.crossCloudFederationRoleArn);
  }

  /** The snapshot still applies when YBA is on the other cloud. */
  @Test
  public void testS3SnapshotIsStampedWhenYbaRunsOnGcp() {
    hostCloud(CloudType.gcp);
    CustomerConfigStorageS3Data s3Data = new CustomerConfigStorageS3Data();
    s3Data.useCrossCloudFederation = true;
    spyBackupHelper.applyCrossCloudFederationFromBackup(
        s3Data, backupWithSnapshot("audience", "arn:aws:iam::123456789012:role/r"));

    assertEquals("audience", s3Data.crossCloudFederationAudience);
    assertEquals("arn:aws:iam::123456789012:role/r", s3Data.crossCloudFederationRoleArn);
  }

  private void hostCloud(CloudType cloud) {
    when(mockHostCloudDetector.getHostCloud()).thenReturn(Optional.ofNullable(cloud));
    when(mockHostCloudDetector.isHostCloud(any())).thenAnswer(inv -> inv.getArgument(0) == cloud);
    when(mockHostCloudDetector.isConfirmedAws()).thenReturn(cloud == CloudType.aws);
  }

  private static Backup backupWithSnapshot(String audience, String roleArn) {
    BackupTableParams params = new BackupTableParams();
    params.crossCloudFederationAudience = audience;
    params.crossCloudFederationRoleArn = roleArn;
    Backup backup = mock(Backup.class);
    when(backup.getBackupInfo()).thenReturn(params);
    return backup;
  }

  /** YBA on GCP -> S3: still federates, and its S3 client takes the federated credentials. */
  @Test
  public void testS3ConfigIsStampedWhenYbaRunsOnGcp() {
    CrossCloudFederationTarget target = stubTarget(CloudType.aws);
    hostCloud(CloudType.gcp);
    CustomerConfigStorageS3Data s3Data = new CustomerConfigStorageS3Data();
    s3Data.useCrossCloudFederation = true;

    spyBackupHelper.applyCrossCloudFederationAudience(s3Data, testUniverse);

    assertEquals(target.audience, s3Data.crossCloudFederationAudience);
    assertTrue(AWSUtil.usesCrossCloudFederationCredentials(s3Data));
  }

  /** YBA on AWS -> S3: the client YBA builds for deletion skips federation for its own role. */
  @Test
  public void testS3ClientSkipsFederationWhenYbaRunsOnAws() {
    stubTarget(CloudType.aws);
    hostCloud(CloudType.aws);
    CustomerConfigStorageS3Data s3Data = new CustomerConfigStorageS3Data();
    // As created through the API: no keys and no IAM role flag, only the federation flag.
    s3Data.useCrossCloudFederation = true;

    spyBackupHelper.applyCrossCloudFederationFromBackup(
        s3Data, backupWithSnapshot("audience", "arn:aws:iam::123456789012:role/r"));

    assertFalse(AWSUtil.usesCrossCloudFederationCredentials(s3Data));
    assertTrue(s3Data.isIAMInstanceProfile);
  }

  /**
   * Off AWS, with the host unknown, or on an EC2-compatible cloud taken for AWS, a keyless
   * federated config is left as it was; one that carries keys keeps them even on AWS.
   */
  @Test
  public void testS3ConfigKeepsItsCredentialsUnlessYbaIsOnConfirmedAws() {
    for (CloudType host : new CloudType[] {null, CloudType.gcp, CloudType.aws}) {
      if (host != null) {
        hostCloud(host);
      }
      if (host == CloudType.aws) {
        // Detected as AWS from IMDSv1 alone, which EC2-compatible clouds also answer.
        when(mockHostCloudDetector.isConfirmedAws()).thenReturn(false);
      }
      CustomerConfigStorageS3Data s3Data = new CustomerConfigStorageS3Data();
      s3Data.useCrossCloudFederation = true;
      Backup backup = backupWithSnapshot(null, null);
      // No snapshot: falls back to the backup's universe, which is gone.
      when(backup.getUniverseUUID()).thenReturn(UUID.randomUUID());

      spyBackupHelper.applyCrossCloudFederationFromBackup(s3Data, backup);

      assertFalse(String.valueOf(host), s3Data.isIAMInstanceProfile);
    }

    hostCloud(CloudType.aws);
    CustomerConfigStorageS3Data withKeys = new CustomerConfigStorageS3Data();
    withKeys.useCrossCloudFederation = true;
    withKeys.awsAccessKeyId = "key";
    spyBackupHelper.applyCrossCloudFederationFromBackup(withKeys, backupWithSnapshot(null, null));
    assertFalse(withKeys.isIAMInstanceProfile);
  }

  /** YBA on AWS -> GCS: still federates with its AWS identity. */
  @Test
  public void testGcsConfigIsStampedWhenYbaRunsOnAws() {
    CrossCloudFederationTarget target = stubTarget(CloudType.gcp);
    hostCloud(CloudType.aws);
    CustomerConfigStorageGCSData gcsData = new CustomerConfigStorageGCSData();
    gcsData.useGcpIam = true;
    gcsData.useCrossCloudFederation = true;

    spyBackupHelper.applyCrossCloudFederationAudience(gcsData, testUniverse);

    assertEquals(target.audience, gcsData.crossCloudFederationAudience);
  }

  @Test
  public void testGcsSnapshotIsNotStampedWhenYbaRunsOnGcp() {
    hostCloud(CloudType.gcp);
    CustomerConfigStorageGCSData gcsData = new CustomerConfigStorageGCSData();
    gcsData.useGcpIam = true;
    gcsData.useCrossCloudFederation = true;

    spyBackupHelper.applyCrossCloudFederationFromBackup(gcsData, backupWithSnapshot("aud", null));

    assertNull(gcsData.crossCloudFederationAudience);
  }

  @Test
  public void testGcsSnapshotIsStampedWhenYbaRunsOnAws() {
    hostCloud(CloudType.aws);
    CustomerConfigStorageGCSData gcsData = new CustomerConfigStorageGCSData();
    gcsData.useGcpIam = true;
    gcsData.useCrossCloudFederation = true;

    spyBackupHelper.applyCrossCloudFederationFromBackup(gcsData, backupWithSnapshot("aud", null));

    assertEquals("aud", gcsData.crossCloudFederationAudience);
  }

  /**
   * Use GCP IAM alone is native GCP access: a federation snapshot does not apply to it while YBA's
   * host has Google credentials of its own, even on AWS.
   */
  @Test
  public void testGcsSnapshotIsNotStampedWithoutFederation() {
    hostCloud(CloudType.aws);
    when(mockGCPUtil.hostHasGcpCredentials()).thenReturn(true);
    CustomerConfigStorageGCSData gcsData = new CustomerConfigStorageGCSData();
    gcsData.useGcpIam = true;
    gcsData.useCrossCloudFederation = false;

    spyBackupHelper.applyCrossCloudFederationFromBackup(gcsData, backupWithSnapshot("aud", null));

    assertNull(gcsData.crossCloudFederationAudience);
  }

  // ---------------------------------------------------------------------------------------------
  // YBA's own identity for work with no universe, or whose universe has no entry for the bucket's
  // cloud: the continuous YBA backup, and backup deletion by a YBA that HA promoted on the other
  // cloud.
  // ---------------------------------------------------------------------------------------------

  private static final String S3_AUDIENCE = "s3-audience";
  private static final String S3_ROLE_ARN = "arn:aws:iam::123456789012:role/yb-fed";
  private static final String GCS_AUDIENCE = "//iam.googleapis.com/projects/1/gcs-audience";

  private static ProviderDetails.CloudInfo cloudInfo(Provider provider) {
    ProviderDetails details = provider.getDetails();
    if (details.getCloudInfo() == null) {
      details.setCloudInfo(new ProviderDetails.CloudInfo());
    }
    return details.getCloudInfo();
  }

  /** A federated on-prem provider of the test customer, as for an on-prem universe on GCP. */
  private void federatedOnPremProvider(String name, CrossCloudFederationTarget... targets) {
    Provider provider = ModelFactory.newProvider(testCustomer, CloudType.onprem, name);
    OnPremCloudInfo info = new OnPremCloudInfo();
    info.enableFederatedIam = true;
    info.crossCloudFederationTargets = List.of(targets);
    cloudInfo(provider).setOnprem(info);
    provider.save();
  }

  /** A federated AWS provider of the test customer, whose nodes reach GCS. */
  private void federatedAwsProvider(CrossCloudFederationTarget... targets) {
    Provider provider = ModelFactory.newProvider(testCustomer, CloudType.aws, "fed-aws");
    AWSCloudInfo info = new AWSCloudInfo();
    info.enableFederatedIam = true;
    info.crossCloudFederationTargets = List.of(targets);
    cloudInfo(provider).setAws(info);
    provider.save();
  }

  private static CustomerConfigStorageS3Data federatedS3() {
    CustomerConfigStorageS3Data s3Data = new CustomerConfigStorageS3Data();
    s3Data.useCrossCloudFederation = true;
    return s3Data;
  }

  private static CustomerConfigStorageGCSData federatedGcs() {
    CustomerConfigStorageGCSData gcsData = new CustomerConfigStorageGCSData();
    gcsData.useGcpIam = true;
    gcsData.useCrossCloudFederation = true;
    return gcsData;
  }

  /** YBA on GCP -> S3 with no universe: YBA takes the entry its providers have for AWS. */
  @Test
  public void testYbaIdentityUsesProvidersEntryWithoutUniverse() {
    hostCloud(CloudType.gcp);
    federatedOnPremProvider(
        "onprem-gcp", CrossCloudFederationTarget.of(CloudType.aws, S3_AUDIENCE, S3_ROLE_ARN));
    CustomerConfigStorageS3Data s3Data = federatedS3();

    assertTrue(spyBackupHelper.applyYbaFederatedIdentity(s3Data, testCustomer.getUuid(), null));

    assertEquals(S3_AUDIENCE, s3Data.crossCloudFederationAudience);
    assertEquals(S3_ROLE_ARN, s3Data.crossCloudFederationRoleArn);
    assertTrue(AWSUtil.usesCrossCloudFederationCredentials(s3Data));
  }

  /** YBA on AWS -> GCS with no universe: YBA takes the entry its providers have for GCP. */
  @Test
  public void testYbaIdentityUsesProvidersGcsEntryOnAws() {
    hostCloud(CloudType.aws);
    federatedAwsProvider(CrossCloudFederationTarget.of(CloudType.gcp, GCS_AUDIENCE, null));
    CustomerConfigStorageGCSData gcsData = federatedGcs();

    assertTrue(spyBackupHelper.applyYbaFederatedIdentity(gcsData, testCustomer.getUuid(), null));

    assertEquals(GCS_AUDIENCE, gcsData.crossCloudFederationAudience);
  }

  private static CustomerConfigStorageGCSData gcpIamGcs() {
    CustomerConfigStorageGCSData gcsData = new CustomerConfigStorageGCSData();
    gcsData.useGcpIam = true;
    return gcsData;
  }

  /**
   * A GCP IAM GCS config made on a YBA on GCP, which needs no federation flag there, is used by its
   * HA standby on AWS once promoted: YBA federates with its providers' entry for GCP instead of
   * calling GCS with no identity.
   */
  @Test
  public void testGcpIamGcsConfigFederatesForYbaOnAws() {
    hostCloud(CloudType.aws);
    federatedAwsProvider(CrossCloudFederationTarget.of(CloudType.gcp, GCS_AUDIENCE, null));
    CustomerConfigStorageGCSData gcsData = gcpIamGcs();

    assertTrue(spyBackupHelper.applyYbaFederatedIdentity(gcsData, testCustomer.getUuid(), null));

    assertTrue(gcsData.useCrossCloudFederation);
    assertEquals(GCS_AUDIENCE, gcsData.crossCloudFederationAudience);
  }

  /** Deleting such a config's backup takes the entry the backup was made with. */
  @Test
  public void testGcpIamGcsBackupDeletionUsesSnapshotOnAws() {
    hostCloud(CloudType.aws);
    CustomerConfigStorageGCSData gcsData = gcpIamGcs();

    spyBackupHelper.applyCrossCloudFederationFromBackup(
        gcsData, backupWithSnapshot(GCS_AUDIENCE, null));

    assertTrue(gcsData.useCrossCloudFederation);
    assertEquals(GCS_AUDIENCE, gcsData.crossCloudFederationAudience);
  }

  /**
   * The storage checks that gate a backup deletion, and a config deletion, read their own copy of
   * the config. On an AWS YBA with no Google credentials, that copy of a GCP IAM GCS config is
   * federated too, with no audience as there is no universe, so GCPUtil defers the check to the
   * nodes instead of calling GCS with no identity. On GCP the copy is left as it is.
   */
  @Test
  public void testGcpIamGcsDeletionCheckDefersOnAws() {
    when(mockStorageUtilFactory.getStorageUtil(eq("GCS"))).thenReturn(mockGCPUtil);
    ArgumentCaptor<CustomerConfigData> checked = ArgumentCaptor.forClass(CustomerConfigData.class);
    CustomerConfig config = gcsIamConfig();

    hostCloud(CloudType.aws);
    spyBackupHelper.validateStorageConfig(config);
    verify(mockGCPUtil).validateStorageConfig(checked.capture());
    assertTrue(
        GCPUtil.isUnresolvedFederationConfig((CustomerConfigStorageGCSData) checked.getValue()));

    Backup backup = mock(Backup.class);
    when(backup.getBackupParamsCollection()).thenReturn(Collections.emptyList());
    spyBackupHelper.validateStorageConfigOnBackup(config, backup);
    verify(mockGCPUtil).validateStorageConfigOnBackup(checked.capture(), any());
    assertTrue(
        GCPUtil.isUnresolvedFederationConfig((CustomerConfigStorageGCSData) checked.getValue()));

    hostCloud(CloudType.gcp);
    spyBackupHelper.validateStorageConfig(config);
    verify(mockGCPUtil, times(2)).validateStorageConfig(checked.capture());
    assertFalse(((CustomerConfigStorageGCSData) checked.getValue()).useCrossCloudFederation);
  }

  /**
   * A backup or restore check with a universe defers too: the universe's gcp entry is not stamped
   * on a config federated only in memory, so YBA does not probe the bucket as itself, which the
   * pool may not admit, where it skipped the check before.
   */
  @Test
  public void testGcpIamGcsPrecheckWithUniverseDefersOnAws() {
    Universe universe = universeOnFederatingProvider(CloudType.aws, true);
    hostCloud(CloudType.aws);
    CustomerConfigStorageGCSData gcsData = gcpIamGcs();

    spyBackupHelper.applyCrossCloudFederationAudience(gcsData, universe);

    assertTrue(GCPUtil.isUnresolvedFederationConfig(gcsData));
  }

  /** The restore's file check reads such a config federated on AWS as well. */
  @Test
  public void testGcpIamGcsRestoreFileCheckIsFederatedOnAws() {
    when(mockStorageUtilFactory.getStorageUtil(eq("GCS"))).thenReturn(mockGCPUtil);
    hostCloud(CloudType.aws);
    ArgumentCaptor<CustomerConfigData> checked = ArgumentCaptor.forClass(CustomerConfigData.class);

    spyBackupHelper.checkFileExistsOnBackupLocation(
        gcsIamConfig(), Set.of("gs://foo/bk"), testUniverse.getUniverseUUID(), "marker", false);

    verify(mockGCPUtil)
        .checkFileExists(checked.capture(), any(), anyString(), any(UUID.class), anyBoolean());
    assertTrue(
        GCPUtil.isUnresolvedFederationConfig((CustomerConfigStorageGCSData) checked.getValue()));
  }

  /**
   * A YBC restore checks the success marker's locations with its own copy of the config, which is
   * federated on AWS as well, so GCPUtil makes no call to GCS with no identity.
   */
  @Test
  public void testGcpIamGcsYbcRestoreCheckIsFederatedOnAws() {
    when(mockStorageUtilFactory.getStorageUtil(eq("GCS"))).thenReturn(mockGCPUtil);
    when(mockGCPUtil.getRegionLocationsMap(any())).thenCallRealMethod();
    when(mockRuntimeConfGetter.getConfForScope(
            eq(testUniverse), eq(UniverseConfKeys.skipConfigBasedPreflightValidation)))
        .thenReturn(false);
    when(mockConfigService.getOrBadRequest(any(), any())).thenCallRealMethod();
    hostCloud(CloudType.aws);
    YbcBackupResponse successMarker =
        YbcBackupUtil.parseYbcBackupResponse(
            TestUtils.readResource("backup/ybc_success_file_without_regions.json"));
    ArgumentCaptor<CustomerConfigData> checked = ArgumentCaptor.forClass(CustomerConfigData.class);

    spyBackupHelper.validateStorageConfigForYbcRestoreTask(
        gcsIamConfig().getConfigUUID(),
        testCustomer.getUuid(),
        testUniverse.getUniverseUUID(),
        List.of(successMarker));

    verify(mockGCPUtil).checkListObjectsWithYbcSuccessMarkerCloudStore(checked.capture(), any());
    assertTrue(
        GCPUtil.isUnresolvedFederationConfig((CustomerConfigStorageGCSData) checked.getValue()));
  }

  /**
   * Left as it is on GCP, where YBA reaches GCS natively; on an AWS host with Google credentials,
   * which it keeps using; and with a service account key.
   */
  @Test
  public void testGcpIamGcsConfigKeepsItsWayWhereItHasOne() {
    federatedAwsProvider(CrossCloudFederationTarget.of(CloudType.gcp, GCS_AUDIENCE, null));

    hostCloud(CloudType.gcp);
    CustomerConfigStorageGCSData onGcp = gcpIamGcs();
    spyBackupHelper.applyCrossCloudFederationFromBackup(
        onGcp, backupWithSnapshot(GCS_AUDIENCE, null));
    assertFalse(onGcp.useCrossCloudFederation);
    assertNull(onGcp.crossCloudFederationAudience);

    hostCloud(CloudType.aws);
    CustomerConfigStorageGCSData withKey = gcpIamGcs();
    withKey.gcsCredentialsJson = "{}";
    assertTrue(spyBackupHelper.applyYbaFederatedIdentity(withKey, testCustomer.getUuid(), null));
    assertFalse(withKey.useCrossCloudFederation);
    assertNull(withKey.crossCloudFederationAudience);

    when(mockGCPUtil.hostHasGcpCredentials()).thenReturn(true);
    CustomerConfigStorageGCSData withHostCredentials = gcpIamGcs();
    assertTrue(
        spyBackupHelper.applyYbaFederatedIdentity(
            withHostCredentials, testCustomer.getUuid(), null));
    assertFalse(withHostCredentials.useCrossCloudFederation);
    assertNull(withHostCredentials.crossCloudFederationAudience);
  }

  /** With no entry anywhere, YBA reports that it has no way to the bucket. */
  @Test
  public void testGcpIamGcsConfigWithoutEntryOnAwsIsUnreachable() {
    hostCloud(CloudType.aws);

    assertFalse(
        spyBackupHelper.applyYbaFederatedIdentity(gcpIamGcs(), testCustomer.getUuid(), null));
  }

  /**
   * The universe's own entry wins over the one the other providers have, and over the config's IAM
   * role chain.
   */
  @Test
  public void testYbaIdentityPrefersTheUniversesEntry() {
    hostCloud(CloudType.gcp);
    CrossCloudFederationTarget universeTarget = stubTarget(CloudType.aws);
    federatedOnPremProvider(
        "onprem-gcp", CrossCloudFederationTarget.of(CloudType.aws, S3_AUDIENCE, S3_ROLE_ARN));
    CustomerConfigStorageS3Data s3Data = federatedS3();
    s3Data.isIAMInstanceProfile = true;

    assertTrue(
        spyBackupHelper.applyYbaFederatedIdentity(s3Data, testCustomer.getUuid(), testUniverse));

    assertEquals(universeTarget.audience, s3Data.crossCloudFederationAudience);
    assertEquals(universeTarget.roleArn, s3Data.crossCloudFederationRoleArn);
    // The host's own credentials, which can take calls to AWS, are only asked without an entry.
    verify(spyBackupHelper, never()).hostHasAwsCredentials(any(CustomerConfigStorageS3Data.class));
  }

  /**
   * Providers that name different entries leave YBA unable to tell which one admits it; this
   * keyless config has no IAM role flag to fall back on.
   */
  @Test
  public void testYbaIdentityFailsWhenProvidersDisagree() {
    hostCloud(CloudType.gcp);
    federatedOnPremProvider(
        "onprem-1", CrossCloudFederationTarget.of(CloudType.aws, S3_AUDIENCE, S3_ROLE_ARN));
    federatedOnPremProvider(
        "onprem-2",
        CrossCloudFederationTarget.of(
            CloudType.aws, S3_AUDIENCE, "arn:aws:iam::123456789012:role/other"));
    CustomerConfigStorageS3Data s3Data = federatedS3();

    assertFalse(spyBackupHelper.applyYbaFederatedIdentity(s3Data, testCustomer.getUuid(), null));

    assertNull(s3Data.crossCloudFederationAudience);
    assertNull(s3Data.crossCloudFederationRoleArn);
  }

  /** Two providers with the same entry agree. */
  @Test
  public void testYbaIdentityUsesTheEntryProvidersShare() {
    hostCloud(CloudType.gcp);
    federatedOnPremProvider(
        "onprem-1", CrossCloudFederationTarget.of(CloudType.aws, S3_AUDIENCE, S3_ROLE_ARN));
    federatedOnPremProvider(
        "onprem-2", CrossCloudFederationTarget.of(CloudType.aws, S3_AUDIENCE, S3_ROLE_ARN));
    CustomerConfigStorageS3Data s3Data = federatedS3();

    assertTrue(spyBackupHelper.applyYbaFederatedIdentity(s3Data, testCustomer.getUuid(), null));

    assertEquals(S3_ROLE_ARN, s3Data.crossCloudFederationRoleArn);
  }

  /**
   * YBA on GCP with no entry for AWS anywhere has no way to reach an S3 bucket whose config has
   * neither keys nor the IAM role flag.
   */
  @Test
  public void testYbaIdentityFailsOnOtherCloudWithoutEntry() {
    hostCloud(CloudType.gcp);
    // A provider entry for another cloud does not help.
    federatedAwsProvider(CrossCloudFederationTarget.of(CloudType.gcp, GCS_AUDIENCE, null));

    assertFalse(
        spyBackupHelper.applyYbaFederatedIdentity(federatedS3(), testCustomer.getUuid(), null));
  }

  /** With the host cloud unknown, the config is left as before: its own credentials may work. */
  @Test
  public void testYbaIdentityLeavesConfigWhenHostCloudUnknown() {
    hostCloud(null);
    // A provider entry exists, but YBA is not known to run on another cloud.
    federatedOnPremProvider(
        "onprem-gcp", CrossCloudFederationTarget.of(CloudType.aws, S3_AUDIENCE, S3_ROLE_ARN));
    federatedAwsProvider(CrossCloudFederationTarget.of(CloudType.gcp, GCS_AUDIENCE, null));
    CustomerConfigStorageS3Data s3Data = federatedS3();
    s3Data.isIAMInstanceProfile = true;
    CustomerConfigStorageGCSData gcsData = federatedGcs();

    assertTrue(spyBackupHelper.applyYbaFederatedIdentity(s3Data, testCustomer.getUuid(), null));
    assertTrue(spyBackupHelper.applyYbaFederatedIdentity(gcsData, testCustomer.getUuid(), null));

    assertNull(s3Data.crossCloudFederationRoleArn);
    assertFalse(AWSUtil.usesCrossCloudFederationCredentials(s3Data));
    assertNull(gcsData.crossCloudFederationAudience);
  }

  /**
   * A config with the IAM role flag, as the UI and v2 API create a federated one, on GCP: with an
   * entry YBA federates; without one, its IAM chain is kept only when the host gives it something
   * to use, and is otherwise rejected rather than left to fail at every upload.
   */
  @Test
  public void testYbaIdentityForTheIamRoleChainOnGcp() {
    hostCloud(CloudType.gcp);
    CustomerConfigStorageS3Data s3Data = federatedS3();
    s3Data.isIAMInstanceProfile = true;
    assertFalse(spyBackupHelper.applyYbaFederatedIdentity(s3Data, testCustomer.getUuid(), null));

    doReturn(true)
        .when(spyBackupHelper)
        .hostHasAwsCredentials(any(CustomerConfigStorageS3Data.class));
    assertTrue(spyBackupHelper.applyYbaFederatedIdentity(s3Data, testCustomer.getUuid(), null));
    assertFalse(AWSUtil.usesCrossCloudFederationCredentials(s3Data));

    doReturn(false)
        .when(spyBackupHelper)
        .hostHasAwsCredentials(any(CustomerConfigStorageS3Data.class));
    federatedOnPremProvider(
        "onprem-gcp", CrossCloudFederationTarget.of(CloudType.aws, S3_AUDIENCE, S3_ROLE_ARN));
    assertTrue(spyBackupHelper.applyYbaFederatedIdentity(s3Data, testCustomer.getUuid(), null));
    assertTrue(AWSUtil.usesCrossCloudFederationCredentials(s3Data));
  }

  /**
   * YBA on AWS -> GCS with no entry: application default credentials are left to try only when the
   * host resolves application default credentials, or the config has a service account key.
   */
  @Test
  public void testYbaIdentityForGcsWithoutEntryNeedsCredentialsOfItsOwn() {
    hostCloud(CloudType.aws);
    CustomerConfigStorageGCSData gcsData = federatedGcs();
    assertFalse(spyBackupHelper.applyYbaFederatedIdentity(gcsData, testCustomer.getUuid(), null));

    CustomerConfigStorageGCSData withKey = federatedGcs();
    withKey.useGcpIam = false;
    withKey.gcsCredentialsJson = "{}";
    assertTrue(spyBackupHelper.applyYbaFederatedIdentity(withKey, testCustomer.getUuid(), null));

    // Without GCP IAM, only a service account key on the config is its own, and a gcp entry,
    // whose audience the client uses only with GCP IAM, does not stand in for one.
    CustomerConfigStorageGCSData withoutKey = federatedGcs();
    withoutKey.useGcpIam = false;
    assertFalse(
        spyBackupHelper.applyYbaFederatedIdentity(withoutKey, testCustomer.getUuid(), null));
    federatedOnPremProvider(
        "onprem-aws", CrossCloudFederationTarget.of(CloudType.gcp, GCS_AUDIENCE, null));
    assertFalse(
        spyBackupHelper.applyYbaFederatedIdentity(withoutKey, testCustomer.getUuid(), null));
    assertNull(withoutKey.crossCloudFederationAudience);

    when(mockGCPUtil.hostHasGcpCredentials()).thenReturn(true);
    assertTrue(spyBackupHelper.applyYbaFederatedIdentity(gcsData, testCustomer.getUuid(), null));
    assertNull(gcsData.crossCloudFederationAudience);
  }

  /** YBA on AWS -> S3: its own IAM role, even when a provider has an entry for AWS. */
  @Test
  public void testYbaIdentityIsNativeOnTheBucketsCloud() {
    hostCloud(CloudType.aws);
    federatedOnPremProvider(
        "onprem-gcp", CrossCloudFederationTarget.of(CloudType.aws, S3_AUDIENCE, S3_ROLE_ARN));
    CustomerConfigStorageS3Data s3Data = federatedS3();

    assertTrue(spyBackupHelper.applyYbaFederatedIdentity(s3Data, testCustomer.getUuid(), null));

    assertNull(s3Data.crossCloudFederationRoleArn);
    assertTrue(s3Data.isIAMInstanceProfile);
    assertFalse(AWSUtil.usesCrossCloudFederationCredentials(s3Data));
  }

  /**
   * A setup that reaches the bucket keeps its own credentials over the customer-wide entry: access
   * keys, or an IAM credential source that can work on YBA's host. One that cannot, such as
   * EC2_INSTANCE off AWS, does not count, so the entry is used. The IAM_USER profile is stubbed, as
   * it depends on the machine; EC2_INSTANCE goes through the real check, which makes no call off
   * AWS.
   */
  @Test
  public void testYbaIdentityKeepsCredentialsOfItsOwnOverTheProvidersEntry() {
    hostCloud(CloudType.gcp);
    federatedOnPremProvider(
        "onprem-gcp", CrossCloudFederationTarget.of(CloudType.aws, S3_AUDIENCE, S3_ROLE_ARN));

    CustomerConfigStorageS3Data withKeys = federatedS3();
    withKeys.awsAccessKeyId = "key";
    assertTrue(spyBackupHelper.applyYbaFederatedIdentity(withKeys, testCustomer.getUuid(), null));
    assertFalse(AWSUtil.usesCrossCloudFederationCredentials(withKeys));

    // An IAM_USER profile that holds credentials on this host.
    doReturn(true)
        .when(spyBackupHelper)
        .hostHasAwsCredentials(
            argThat(
                s3 -> s3 != null && s3.iamConfig.credentialSource == IAMCredentialSource.IAM_USER));
    CustomerConfigStorageS3Data withIamUser = federatedS3();
    withIamUser.isIAMInstanceProfile = true;
    withIamUser.iamConfig.credentialSource = IAMCredentialSource.IAM_USER;
    assertTrue(
        spyBackupHelper.applyYbaFederatedIdentity(withIamUser, testCustomer.getUuid(), null));
    assertFalse(AWSUtil.usesCrossCloudFederationCredentials(withIamUser));

    // An explicit source that cannot work here is not credentials of its own.
    doCallRealMethod()
        .when(spyBackupHelper)
        .hostHasAwsCredentials(
            argThat(
                s3 ->
                    s3 != null
                        && s3.iamConfig.credentialSource == IAMCredentialSource.EC2_INSTANCE));
    CustomerConfigStorageS3Data withEc2Instance = federatedS3();
    withEc2Instance.isIAMInstanceProfile = true;
    withEc2Instance.iamConfig.credentialSource = IAMCredentialSource.EC2_INSTANCE;
    assertTrue(
        spyBackupHelper.applyYbaFederatedIdentity(withEc2Instance, testCustomer.getUuid(), null));
    assertTrue(AWSUtil.usesCrossCloudFederationCredentials(withEc2Instance));
  }

  /**
   * With the IAM role flag set, S3 access keys are not used (the IAM chain is), so they are not
   * credentials of its own: the entry is used, or without one the config is rejected with advice to
   * clear the flag.
   */
  @Test
  public void testYbaIdentityIgnoresKeysUnderTheIamRoleFlag() {
    hostCloud(CloudType.gcp);
    CustomerConfigStorageS3Data s3Data = federatedS3();
    s3Data.isIAMInstanceProfile = true;
    s3Data.awsAccessKeyId = "key";
    assertFalse(spyBackupHelper.applyYbaFederatedIdentity(s3Data, testCustomer.getUuid(), null));

    CustomerConfig config = new CustomerConfig();
    config.setCustomerUUID(testCustomer.getUuid());
    config.setConfigName("fed-s3");
    PlatformServiceException e =
        assertThrows(
            PlatformServiceException.class,
            () -> spyBackupHelper.requireYbaFederatedIdentity(config, s3Data));
    assertTrue(e.getMessage(), e.getMessage().contains("clear the IAM role flag"));

    federatedOnPremProvider(
        "onprem-gcp", CrossCloudFederationTarget.of(CloudType.aws, S3_AUDIENCE, S3_ROLE_ARN));
    assertTrue(spyBackupHelper.applyYbaFederatedIdentity(s3Data, testCustomer.getUuid(), null));
    assertTrue(AWSUtil.usesCrossCloudFederationCredentials(s3Data));
  }

  /**
   * The advice names what the config's IAM credential source needs on the host, with the IAM role
   * flag set or, when it is not, once it is.
   */
  @Test
  public void testRequireYbaIdentityNamesWhatTheSourceNeeds() {
    hostCloud(CloudType.gcp);
    CustomerConfig config = new CustomerConfig();
    config.setCustomerUUID(testCustomer.getUuid());
    config.setConfigName("fed-s3");
    Map<IAMCredentialSource, String> needs =
        Map.of(
            IAMCredentialSource.IAM_USER, "the AWS profile 'default'",
            IAMCredentialSource.WEB_TOKEN, "AWS_WEB_IDENTITY_TOKEN_FILE, with AWS_ROLE_ARN",
            IAMCredentialSource.ASSUME_INSTANCE_ROLE, "AWS_CONTAINER_CREDENTIALS_FULL_URI",
            IAMCredentialSource.EC2_INSTANCE, "switch its IAM credential source from EC2_INSTANCE");
    for (boolean iamRoleFlag : new boolean[] {true, false}) {
      for (Map.Entry<IAMCredentialSource, String> need : needs.entrySet()) {
        CustomerConfigStorageS3Data s3Data = federatedS3();
        s3Data.isIAMInstanceProfile = iamRoleFlag;
        s3Data.iamConfig.credentialSource = need.getKey();
        PlatformServiceException e =
            assertThrows(
                PlatformServiceException.class,
                () -> spyBackupHelper.requireYbaFederatedIdentity(config, s3Data));
        assertTrue(e.getMessage(), e.getMessage().contains(need.getValue()));
        assertTrue(
            e.getMessage(),
            e.getMessage()
                .contains(iamRoleFlag ? "clear the IAM role flag" : "set its IAM role flag and"));
      }
    }
  }

  /** Providers whose gcp entries share the audience agree, whatever unused role ARN they carry. */
  @Test
  public void testYbaIdentityGcpEntriesAgreeOnTheAudience() {
    hostCloud(CloudType.aws);
    federatedOnPremProvider(
        "onprem-1", CrossCloudFederationTarget.of(CloudType.gcp, GCS_AUDIENCE, null));
    federatedOnPremProvider(
        "onprem-2", CrossCloudFederationTarget.of(CloudType.gcp, GCS_AUDIENCE, S3_ROLE_ARN));
    CustomerConfigStorageGCSData gcsData = federatedGcs();

    assertTrue(spyBackupHelper.applyYbaFederatedIdentity(gcsData, testCustomer.getUuid(), null));

    assertEquals(GCS_AUDIENCE, gcsData.crossCloudFederationAudience);
  }

  /**
   * The host's AWS credentials are found by resolving the config's IAM credential chain through the
   * SDK: a profile with keys counts, one with just a region, as `aws configure set region` writes,
   * does not, nor does an SSO profile, as YBA does not ship the SSO module. Only sources that
   * resolve without the network are tried here.
   */
  @Test
  public void testHostAwsCredentialsResolveThroughTheIamChain() throws Exception {
    Assume.assumeTrue(
        "the host has AWS credentials in its environment",
        System.getenv("AWS_CONTAINER_CREDENTIALS_FULL_URI") == null
            && System.getenv("AWS_CONTAINER_CREDENTIALS_RELATIVE_URI") == null
            && (System.getenv("AWS_WEB_IDENTITY_TOKEN_FILE") == null
                || System.getenv("AWS_ROLE_ARN") == null));
    BackupHelper helper =
        new BackupHelper(
            mockYbcManager,
            mockService,
            mockConfigService,
            mockRuntimeConfGetter,
            mockStorageUtilFactory,
            mockCommissioner,
            mockValidateReplicationInfo,
            mockNodeUniverseManager,
            mockYbcBackupUtil,
            mockGCPUtil,
            mockSoftwareUpgradeHelper,
            mockHostCloudDetector,
            mockNodeCloudDetector,
            app.injector().instanceOf(PlatformExecutorFactory.class),
            app.injector().instanceOf(CoordinatedShutdown.class));
    File config = File.createTempFile("aws-config", "");
    File credentials = File.createTempFile("aws-credentials", "");
    config.deleteOnExit();
    credentials.deleteOnExit();
    String oldConfig = System.setProperty("aws.configFile", config.getPath());
    String oldCredentials = System.setProperty("aws.sharedCredentialsFile", credentials.getPath());
    try {
      Files.writeString(config.toPath(), "[default]\nregion = us-west-2\n");
      assertFalse(helper.hostHasAwsCredentials(iamS3(IAMCredentialSource.IAM_USER, "default")));

      Files.writeString(
          credentials.toPath(),
          "[default]\naws_access_key_id = AKIDEXAMPLE\naws_secret_access_key = secret\n");
      assertTrue(helper.hostHasAwsCredentials(iamS3(IAMCredentialSource.IAM_USER, "default")));
      // The chain gets past the web identity source, which has no AWS_ROLE_ARN, to the profile.
      assertTrue(helper.hostHasAwsCredentials(iamS3(IAMCredentialSource.DEFAULT, "default")));
      assertFalse(helper.hostHasAwsCredentials(iamS3(IAMCredentialSource.IAM_USER, "other")));
      // Container credentials, which this host does not have, and AWS instance metadata, which is
      // not asked for off AWS.
      assertFalse(
          helper.hostHasAwsCredentials(iamS3(IAMCredentialSource.ASSUME_INSTANCE_ROLE, "default")));
      assertFalse(helper.hostHasAwsCredentials(iamS3(IAMCredentialSource.EC2_INSTANCE, "default")));

      Files.writeString(credentials.toPath(), "");
      Files.writeString(
          config.toPath(),
          "[default]\nsso_start_url = https://example.awsapps.com/start\nsso_region ="
              + " us-east-1\nsso_account_id = 123456789012\nsso_role_name = r\n");
      assertFalse(helper.hostHasAwsCredentials(iamS3(IAMCredentialSource.IAM_USER, "default")));
    } finally {
      restoreProperty("aws.configFile", oldConfig);
      restoreProperty("aws.sharedCredentialsFile", oldCredentials);
    }
  }

  private static CustomerConfigStorageS3Data iamS3(IAMCredentialSource source, String profile) {
    CustomerConfigStorageS3Data s3 = new CustomerConfigStorageS3Data();
    s3.isIAMInstanceProfile = true;
    s3.iamConfig.credentialSource = source;
    s3.iamConfig.iamUserProfile = profile;
    return s3;
  }

  /**
   * A failure to read the customer's providers is reported with its cause, not taken for "no entry"
   * with advice to add one, and deletion only logs it.
   */
  @Test
  public void testCustomerFederationTargetLookupFailureIsReported() {
    hostCloud(CloudType.gcp);
    CustomerConfigStorageS3Data s3Data = federatedS3();
    Backup backup = backupWithSnapshot(null, null);
    when(backup.getCustomerUUID()).thenReturn(testCustomer.getUuid());
    when(backup.getUniverseUUID()).thenReturn(UUID.randomUUID());
    try (MockedStatic<Provider> providers = Mockito.mockStatic(Provider.class)) {
      providers
          .when(() -> Provider.getAll(any(UUID.class)))
          .thenThrow(new RuntimeException("provider lookup failed"));

      PlatformServiceException e =
          assertThrows(
              PlatformServiceException.class,
              () ->
                  spyBackupHelper.applyYbaFederatedIdentity(s3Data, testCustomer.getUuid(), null));
      assertEquals(INTERNAL_SERVER_ERROR, e.getHttpStatus());
      assertTrue(e.getMessage(), e.getMessage().contains("provider lookup failed"));

      spyBackupHelper.applyCrossCloudFederationFromBackup(s3Data, backup);
    }
    assertFalse(AWSUtil.usesCrossCloudFederationCredentials(s3Data));
  }

  private static void restoreProperty(String key, String value) {
    if (value == null) {
      System.clearProperty(key);
    } else {
      System.setProperty(key, value);
    }
  }

  /** YBA on AWS -> GCS with application default credentials on the host keeps using them. */
  @Test
  public void testYbaIdentityKeepsTheHostsGcpCredentialsOverTheProvidersEntry() {
    hostCloud(CloudType.aws);
    federatedAwsProvider(CrossCloudFederationTarget.of(CloudType.gcp, GCS_AUDIENCE, null));
    when(mockGCPUtil.hostHasGcpCredentials()).thenReturn(true);
    CustomerConfigStorageGCSData gcsData = federatedGcs();

    assertTrue(spyBackupHelper.applyYbaFederatedIdentity(gcsData, testCustomer.getUuid(), null));

    assertNull(gcsData.crossCloudFederationAudience);
  }

  /**
   * Only a host that can present the identity an entry calls for is given one: GCP for S3, a
   * confirmed AWS host for GCS. Elsewhere the config keeps its own credentials and is not rejected.
   */
  @Test
  public void testYbaIdentityFederatesOnlyFromAHostThatCanPresentIt() {
    federatedOnPremProvider(
        "onprem-gcp", CrossCloudFederationTarget.of(CloudType.aws, S3_AUDIENCE, S3_ROLE_ARN));
    federatedAwsProvider(CrossCloudFederationTarget.of(CloudType.gcp, GCS_AUDIENCE, null));

    hostCloud(CloudType.azu);
    CustomerConfigStorageS3Data withIamRole = federatedS3();
    withIamRole.isIAMInstanceProfile = true;
    CustomerConfigStorageS3Data keyless = federatedS3();
    CustomerConfigStorageGCSData gcsData = federatedGcs();
    assertTrue(
        spyBackupHelper.applyYbaFederatedIdentity(withIamRole, testCustomer.getUuid(), null));
    assertTrue(spyBackupHelper.applyYbaFederatedIdentity(keyless, testCustomer.getUuid(), null));
    assertTrue(spyBackupHelper.applyYbaFederatedIdentity(gcsData, testCustomer.getUuid(), null));
    assertNull(withIamRole.crossCloudFederationRoleArn);
    assertNull(keyless.crossCloudFederationRoleArn);
    assertNull(gcsData.crossCloudFederationAudience);

    // Detected as AWS from IMDSv1 alone, which EC2-compatible clouds also answer.
    hostCloud(CloudType.aws);
    when(mockHostCloudDetector.isConfirmedAws()).thenReturn(false);
    CustomerConfigStorageGCSData unconfirmed = federatedGcs();
    assertTrue(
        spyBackupHelper.applyYbaFederatedIdentity(unconfirmed, testCustomer.getUuid(), null));
    assertNull(unconfirmed.crossCloudFederationAudience);
  }

  /** Deleting a pre-snapshot backup uses the universe's entry ahead of the config's keys. */
  @Test
  public void testDeletionWithoutSnapshotUsesTheUniversesEntryAheadOfKeys() {
    hostCloud(CloudType.gcp);
    // Only for the backup's own universe, so a lookup that lost the universe gets nothing.
    CrossCloudFederationTarget universeTarget =
        CrossCloudFederationTarget.of(CloudType.aws, S3_AUDIENCE, S3_ROLE_ARN);
    doReturn(universeTarget)
        .when(spyBackupHelper)
        .resolveCrossCloudFederationTarget(
            argThat(u -> u != null && testUniverse.getUniverseUUID().equals(u.getUniverseUUID())),
            eq(CloudType.aws));
    Backup backup = backupWithSnapshot(null, null);
    when(backup.getCustomerUUID()).thenReturn(testCustomer.getUuid());
    when(backup.getUniverseUUID()).thenReturn(testUniverse.getUniverseUUID());
    CustomerConfigStorageS3Data s3Data = federatedS3();
    s3Data.awsAccessKeyId = "key";

    spyBackupHelper.applyCrossCloudFederationFromBackup(s3Data, backup);

    assertEquals(universeTarget.roleArn, s3Data.crossCloudFederationRoleArn);
  }

  /** A config that is not federated is left alone wherever YBA runs. */
  @Test
  public void testYbaIdentityIgnoresConfigWithoutFederation() {
    hostCloud(CloudType.gcp);
    CustomerConfigStorageS3Data s3Data = new CustomerConfigStorageS3Data();

    assertTrue(spyBackupHelper.applyYbaFederatedIdentity(s3Data, testCustomer.getUuid(), null));

    assertNull(s3Data.crossCloudFederationAudience);
  }

  /**
   * After HA promotes the YBA on GCP, deleting an AWS universe's S3 backup: the backup has no
   * snapshot and its universe no entry for AWS, so YBA takes the one its providers have.
   */
  @Test
  public void testDeletionFromOtherCloudUsesProvidersEntry() {
    hostCloud(CloudType.gcp);
    federatedOnPremProvider(
        "onprem-gcp", CrossCloudFederationTarget.of(CloudType.aws, S3_AUDIENCE, S3_ROLE_ARN));
    Backup backup = backupWithSnapshot(null, null);
    when(backup.getCustomerUUID()).thenReturn(testCustomer.getUuid());
    when(backup.getUniverseUUID()).thenReturn(testUniverse.getUniverseUUID());
    CustomerConfigStorageS3Data s3Data = federatedS3();

    spyBackupHelper.applyCrossCloudFederationFromBackup(s3Data, backup);

    assertEquals(S3_AUDIENCE, s3Data.crossCloudFederationAudience);
    assertEquals(S3_ROLE_ARN, s3Data.crossCloudFederationRoleArn);
  }

  /**
   * Deleting a config's backups looks at the host's credentials and the customer's providers once
   * for all of them, as the answer does not depend on the backup.
   */
  @Test
  public void testDeletionOfAConfigsBackupsResolvesItsIdentityOnce() {
    hostCloud(CloudType.gcp);
    federatedOnPremProvider(
        "onprem-gcp", CrossCloudFederationTarget.of(CloudType.aws, S3_AUDIENCE, S3_ROLE_ARN));
    BackupHelper.ConfigIdentity configIdentity = new BackupHelper.ConfigIdentity();
    for (int i = 0; i < 3; i++) {
      Backup backup = backupWithSnapshot(null, null);
      when(backup.getCustomerUUID()).thenReturn(testCustomer.getUuid());
      when(backup.getUniverseUUID()).thenReturn(testUniverse.getUniverseUUID());
      CustomerConfigStorageS3Data s3Data = federatedS3();
      s3Data.isIAMInstanceProfile = true;

      spyBackupHelper.applyCrossCloudFederationFromBackup(s3Data, backup, configIdentity);

      assertEquals(S3_ROLE_ARN, s3Data.crossCloudFederationRoleArn);
    }
    verify(spyBackupHelper, times(1)).hostHasAwsCredentials(any(CustomerConfigStorageS3Data.class));
    verify(spyBackupHelper, times(1)).resolveCustomerFederationTarget(any(), eq(CloudType.aws));
  }

  /** Work that needs the bucket fails with what to change, naming the storage config. */
  @Test
  public void testRequireYbaIdentityExplainsWhatIsMissing() {
    hostCloud(CloudType.gcp);
    CustomerConfig config = new CustomerConfig();
    config.setCustomerUUID(testCustomer.getUuid());
    config.setConfigName("fed-s3");

    PlatformServiceException e =
        assertThrows(
            PlatformServiceException.class,
            () -> spyBackupHelper.requireYbaFederatedIdentity(config, federatedS3()));

    assertTrue(e.getMessage(), e.getMessage().contains("YBA runs on GCP"));
    assertTrue(e.getMessage(), e.getMessage().contains("S3 bucket of storage config fed-s3"));
    assertTrue(e.getMessage(), e.getMessage().contains("usable aws entry"));
    // Each way out: an entry, matching entries, or credentials on the config itself.
    assertTrue(e.getMessage(), e.getMessage().contains("make the providers' aws entries match"));
    assertTrue(e.getMessage(), e.getMessage().contains("set access keys on the storage config"));
    // Without the IAM role flag, the host's credentials count only once the flag is set.
    assertTrue(e.getMessage(), e.getMessage().contains("set its IAM role flag"));

    // An EC2_INSTANCE source can never work off AWS: the advice is to switch it.
    CustomerConfigStorageS3Data withEc2Instance = federatedS3();
    withEc2Instance.isIAMInstanceProfile = true;
    withEc2Instance.iamConfig.credentialSource = IAMCredentialSource.EC2_INSTANCE;
    PlatformServiceException ec2 =
        assertThrows(
            PlatformServiceException.class,
            () -> spyBackupHelper.requireYbaFederatedIdentity(config, withEc2Instance));
    assertTrue(
        ec2.getMessage(),
        ec2.getMessage().contains("switch its IAM credential source from EC2_INSTANCE"));
  }

  /** The GCS error names the GCS fixes: a gcp entry, or a service account key on the config. */
  @Test
  public void testRequireYbaIdentityExplainsWhatIsMissingForGcs() {
    hostCloud(CloudType.aws);
    CustomerConfig config = new CustomerConfig();
    config.setCustomerUUID(testCustomer.getUuid());
    config.setConfigName("fed-gcs");

    PlatformServiceException e =
        assertThrows(
            PlatformServiceException.class,
            () -> spyBackupHelper.requireYbaFederatedIdentity(config, federatedGcs()));

    assertTrue(e.getMessage(), e.getMessage().contains("YBA runs on AWS"));
    assertTrue(e.getMessage(), e.getMessage().contains("GCS bucket of storage config fed-gcs"));
    assertTrue(e.getMessage(), e.getMessage().contains("usable gcp entry"));
    assertTrue(e.getMessage(), e.getMessage().contains("turn off GCP IAM"));
    // Or the host's own application default credentials.
    assertTrue(e.getMessage(), e.getMessage().contains("GOOGLE_APPLICATION_CREDENTIALS"));
    assertTrue(e.getMessage(), e.getMessage().contains("service account key"));
  }
}
