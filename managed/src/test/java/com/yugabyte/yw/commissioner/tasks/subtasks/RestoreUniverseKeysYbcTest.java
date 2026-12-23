// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.commissioner.tasks.subtasks;

import static org.junit.Assert.assertEquals;
import static org.junit.Assert.assertThrows;
import static org.mockito.ArgumentMatchers.any;
import static org.mockito.ArgumentMatchers.anyString;
import static org.mockito.ArgumentMatchers.eq;
import static org.mockito.Mockito.mock;
import static org.mockito.Mockito.when;

import com.yugabyte.yw.commissioner.AbstractTaskBase;
import com.yugabyte.yw.common.FakeDBApplication;
import com.yugabyte.yw.common.ModelFactory;
import com.yugabyte.yw.forms.RestoreBackupParams;
import com.yugabyte.yw.forms.RestoreBackupParams.BackupStorageInfo;
import com.yugabyte.yw.models.Customer;
import com.yugabyte.yw.models.Universe;
import com.yugabyte.yw.models.configs.CustomerConfig;
import com.yugabyte.yw.models.configs.data.CustomerConfigData;
import java.util.Collections;
import java.util.UUID;
import java.util.concurrent.CancellationException;
import org.junit.Test;
import org.yb.CommonTypes.TableType;
import org.yb.client.YBClientApi;
import org.yb.util.Pair;
import org.yb.ybc.CloudStoreSpec;

public class RestoreUniverseKeysYbcTest extends FakeDBApplication {

  /** The task executor records an abort only when the exception it gets is a cancellation. */
  @Test
  public void testAbortDuringSuccessMarkerDownloadIsRethrown() throws Exception {
    Customer customer = ModelFactory.testCustomer();
    Universe universe = ModelFactory.createUniverse(customer.getId());
    CustomerConfig storageConfig = ModelFactory.createS3StorageConfig(customer, "test_S3_keys");
    YBClientApi mockClient = mock(YBClientApi.class);
    when(mockService.getUniverseClient(any())).thenReturn(mockClient);
    when(mockClient.isEncryptionEnabled()).thenReturn(new Pair<>(false, ""));
    when(mockStorageUtilFactory.getStorageUtil(eq("S3"))).thenReturn(mockAWSUtil);
    when(mockAWSUtil.createDsmCloudStoreSpec(anyString(), any(CustomerConfigData.class), any()))
        .thenReturn(CloudStoreSpec.getDefaultInstance());
    CancellationException abort = new CancellationException("Success marker download aborted");
    when(mockYbcManager.downloadSuccessMarker(any(), any(UUID.class), anyString()))
        .thenThrow(abort);

    BackupStorageInfo storageInfo = new BackupStorageInfo();
    storageInfo.backupType = TableType.YQL_TABLE_TYPE;
    storageInfo.keyspace = "foo";
    storageInfo.storageLocation = "s3://foo/univ-000/backup-000";
    RestoreBackupParams params = new RestoreBackupParams();
    params.setUniverseUUID(universe.getUniverseUUID());
    params.customerUUID = customer.getUuid();
    params.storageConfigUUID = storageConfig.getConfigUUID();
    params.backupStorageInfoList = Collections.singletonList(storageInfo);
    RestoreUniverseKeysYbc task = AbstractTaskBase.createTask(RestoreUniverseKeysYbc.class);
    task.initialize(params);
    task.setUserTaskUUID(UUID.randomUUID());

    CancellationException e = assertThrows(CancellationException.class, task::run);
    assertEquals(abort, e);
  }
}
