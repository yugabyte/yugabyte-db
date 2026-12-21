// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.commissioner.tasks.subtasks;

import static org.junit.Assert.assertEquals;
import static org.junit.Assert.assertThrows;
import static org.mockito.ArgumentMatchers.any;
import static org.mockito.ArgumentMatchers.anyBoolean;
import static org.mockito.ArgumentMatchers.eq;
import static org.mockito.Mockito.never;
import static org.mockito.Mockito.verify;
import static org.mockito.Mockito.when;

import com.yugabyte.yw.commissioner.AbstractTaskBase;
import com.yugabyte.yw.common.FakeDBApplication;
import com.yugabyte.yw.common.ModelFactory;
import com.yugabyte.yw.forms.RestoreBackupParams;
import com.yugabyte.yw.forms.RestoreBackupParams.BackupStorageInfo;
import com.yugabyte.yw.models.Customer;
import com.yugabyte.yw.models.Universe;
import com.yugabyte.yw.models.configs.CustomerConfig;
import java.util.ArrayList;
import java.util.Set;
import org.junit.Before;
import org.junit.Test;

public class RestorePreflightValidateTest extends FakeDBApplication {

  private static final String LOCATION = "s3://bucket/univ/db1";

  private Customer customer;
  private Universe universe;
  private CustomerConfig storageConfig;

  @Before
  public void setUp() {
    customer = ModelFactory.testCustomer();
    universe = ModelFactory.createUniverse(customer.getId());
    storageConfig = ModelFactory.createS3StorageConfig(customer, "restore-preflight");
    when(mockStorageUtilFactory.getStorageUtil(eq("S3"))).thenReturn(mockAWSUtil);
    // Stops the task after the storage checks; the rest of the preflight isn't under test.
    when(mockBackupHelper.restorePreflightWithoutBackupObject(any(), any(), anyBoolean()))
        .thenThrow(new RuntimeException("past the storage checks"));
  }

  private void run(boolean validateStorageConfigInTask) {
    RestoreBackupParams params = new RestoreBackupParams();
    params.customerUUID = customer.getUuid();
    params.setUniverseUUID(universe.getUniverseUUID());
    params.storageConfigUUID = storageConfig.getConfigUUID();
    params.validateStorageConfigInTask = validateStorageConfigInTask;
    params.backupStorageInfoList = new ArrayList<>();
    BackupStorageInfo storageInfo = new BackupStorageInfo();
    storageInfo.keyspace = "db1";
    storageInfo.storageLocation = LOCATION;
    params.backupStorageInfoList.add(storageInfo);
    RestorePreflightValidate task = AbstractTaskBase.createTask(RestorePreflightValidate.class);
    task.initialize(params);
    RuntimeException stopped = assertThrows(RuntimeException.class, task::run);
    assertEquals("past the storage checks", stopped.getMessage());
  }

  @Test
  public void aV2RestoreChecksTheStorageFromYba() {
    run(true);
    verify(mockAWSUtil)
        .validateStorageConfigOnDefaultLocationsList(any(), eq(Set.of(LOCATION)), eq(false));
  }

  @Test
  public void aV1RestoreLeavesThatCheckToItsRequest() {
    run(false);
    verify(mockAWSUtil, never())
        .validateStorageConfigOnDefaultLocationsList(any(), any(), anyBoolean());
  }
}
