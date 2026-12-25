// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.commissioner.tasks.subtasks;

import static org.junit.Assert.assertEquals;
import static org.junit.Assert.assertThrows;
import static org.mockito.ArgumentMatchers.any;
import static org.mockito.ArgumentMatchers.argThat;
import static org.mockito.Mockito.doThrow;
import static org.mockito.Mockito.verify;

import com.yugabyte.yw.commissioner.AbstractTaskBase;
import com.yugabyte.yw.common.FakeDBApplication;
import com.yugabyte.yw.common.ModelFactory;
import com.yugabyte.yw.forms.BackupTableParams;
import com.yugabyte.yw.models.Backup;
import com.yugabyte.yw.models.Backup.BackupState;
import com.yugabyte.yw.models.Customer;
import com.yugabyte.yw.models.configs.CustomerConfig;
import java.util.ArrayList;
import java.util.List;
import java.util.UUID;
import junitparams.JUnitParamsRunner;
import junitparams.Parameters;
import junitparams.naming.TestCaseName;
import org.junit.Before;
import org.junit.Test;
import org.junit.runner.RunWith;

@RunWith(JUnitParamsRunner.class)
public class DeleteBackupYbTest extends FakeDBApplication {
  private Customer defaultCustomer;
  private Backup backup;
  private CustomerConfig s3StorageConfig;

  @Before
  public void setUp() {
    UUID universeUUID = UUID.randomUUID();
    defaultCustomer = ModelFactory.testCustomer();
    s3StorageConfig = ModelFactory.createS3StorageConfig(defaultCustomer, "TEST1");
    backup =
        ModelFactory.createBackup(
            defaultCustomer.getUuid(), universeUUID, s3StorageConfig.getConfigUUID());
  }

  @Test
  @Parameters({"InProgress", "DeleteInProgress", "QueuedForDeletion"})
  @TestCaseName("testFailureWithInValidStateWhenState:{0}")
  public void testFailureWithInValidState(BackupState state) {
    backup.setState(state);
    backup.save();
    DeleteBackupYb.Params params = new DeleteBackupYb.Params();
    params.backupUUID = backup.getBackupUUID();
    params.customerUUID = defaultCustomer.getUuid();
    DeleteBackupYb deleteBackupTask = AbstractTaskBase.createTask(DeleteBackupYb.class);
    deleteBackupTask.initialize(params);
    deleteBackupTask.run();
    backup.refresh();
    assertEquals(state, backup.getState());
  }

  @Test
  @TestCaseName("testSuccessWithValidStateWhenState:{0}")
  @Parameters({"Failed", "Skipped", "FailedToDelete", "Stopped", "Completed"})
  public void testSuccessWithValidState(BackupState state) {
    backup.transitionState(state);
    DeleteBackupYb.Params params = new DeleteBackupYb.Params();
    params.backupUUID = backup.getBackupUUID();
    params.customerUUID = defaultCustomer.getUuid();
    DeleteBackupYb deleteBackupTask = AbstractTaskBase.createTask(DeleteBackupYb.class);
    deleteBackupTask.initialize(params);
    deleteBackupTask.run();
    backup.refresh();
    assertEquals(BackupState.QueuedForDeletion, backup.getState());
  }

  @Test
  public void testFailureWithInvalidStorageConfigUUID() {
    UUID invalidStorageConfigUUID = UUID.randomUUID();
    Backup backup =
        ModelFactory.createBackup(
            defaultCustomer.getUuid(), UUID.randomUUID(), invalidStorageConfigUUID);
    backup.transitionState(BackupState.Completed);
    DeleteBackupYb.Params params = new DeleteBackupYb.Params();
    params.backupUUID = backup.getBackupUUID();
    params.customerUUID = defaultCustomer.getUuid();
    DeleteBackupYb deleteBackupTask = AbstractTaskBase.createTask(DeleteBackupYb.class);
    deleteBackupTask.initialize(params);
    doThrow(new RuntimeException("Invalid StorageConfig UUID: " + invalidStorageConfigUUID))
        .when(mockBackupHelper)
        .validateStorageConfigOnBackup(any());
    RuntimeException re = assertThrows(RuntimeException.class, () -> deleteBackupTask.run());
    assertEquals("Invalid StorageConfig UUID: " + invalidStorageConfigUUID, re.getMessage());
    backup.refresh();
    assertEquals(BackupState.FailedToDelete, backup.getState());
  }

  @Test
  public void testFailureWithInProgressIncrementalBackup() {
    Backup fullBackup =
        ModelFactory.createBackup(
            defaultCustomer.getUuid(), UUID.randomUUID(), s3StorageConfig.getConfigUUID());
    fullBackup.transitionState(BackupState.Completed);
    DeleteBackupYb.Params params = new DeleteBackupYb.Params();
    params.backupUUID = fullBackup.getBackupUUID();
    params.customerUUID = defaultCustomer.getUuid();
    Backup incrementalBackup1 =
        ModelFactory.createBackup(
            defaultCustomer.getUuid(), UUID.randomUUID(), s3StorageConfig.getConfigUUID());
    Backup incrementalBackup2 =
        ModelFactory.createBackup(
            defaultCustomer.getUuid(), UUID.randomUUID(), s3StorageConfig.getConfigUUID());
    incrementalBackup1.transitionState(BackupState.Completed);
    incrementalBackup1.setBaseBackupUUID(fullBackup.getBackupUUID());
    incrementalBackup1.save();
    incrementalBackup2.transitionState(BackupState.InProgress);
    incrementalBackup2.setBaseBackupUUID(fullBackup.getBackupUUID());
    incrementalBackup2.save();
    DeleteBackupYb deleteBackupTask = AbstractTaskBase.createTask(DeleteBackupYb.class);
    deleteBackupTask.initialize(params);
    RuntimeException re = assertThrows(RuntimeException.class, () -> deleteBackupTask.run());
    assertEquals(
        "Cannot delete backup "
            + fullBackup.getBackupUUID()
            + " as a incremental/full backup is in progress.",
        re.getMessage());
    fullBackup.refresh();
    assertEquals(BackupState.Completed, fullBackup.getState());
    incrementalBackup1.refresh();
    assertEquals(BackupState.Completed, incrementalBackup1.getState());
    incrementalBackup2.refresh();
    assertEquals(BackupState.InProgress, incrementalBackup2.getState());
  }

  @Test
  public void testDeleteIncrementalBackupChain() {
    Backup fullBackup =
        ModelFactory.createBackup(
            defaultCustomer.getUuid(), UUID.randomUUID(), s3StorageConfig.getConfigUUID());
    fullBackup.transitionState(BackupState.Completed);
    DeleteBackupYb.Params params = new DeleteBackupYb.Params();
    params.backupUUID = fullBackup.getBackupUUID();
    params.customerUUID = defaultCustomer.getUuid();
    Backup incrementalBackup1 =
        ModelFactory.createBackup(
            defaultCustomer.getUuid(), UUID.randomUUID(), s3StorageConfig.getConfigUUID());
    Backup incrementalBackup2 =
        ModelFactory.createBackup(
            defaultCustomer.getUuid(), UUID.randomUUID(), s3StorageConfig.getConfigUUID());
    incrementalBackup1.transitionState(BackupState.Completed);
    incrementalBackup1.setBaseBackupUUID(fullBackup.getBackupUUID());
    incrementalBackup1.save();
    incrementalBackup2.transitionState(BackupState.Completed);
    incrementalBackup2.setBaseBackupUUID(fullBackup.getBackupUUID());
    incrementalBackup2.save();
    DeleteBackupYb deleteBackupTask = AbstractTaskBase.createTask(DeleteBackupYb.class);
    deleteBackupTask.initialize(params);
    deleteBackupTask.run();
    fullBackup.refresh();
    assertEquals(BackupState.QueuedForDeletion, fullBackup.getState());
    incrementalBackup1.refresh();
    assertEquals(BackupState.QueuedForDeletion, incrementalBackup1.getState());
    incrementalBackup2.refresh();
    assertEquals(BackupState.QueuedForDeletion, incrementalBackup2.getState());
  }

  @Test
  public void testOverrideStorageConfigIsRecordedOnTheQueuedChain() {
    CustomerConfig override = ModelFactory.createS3StorageConfig(defaultCustomer, "TEST2");
    backup.transitionState(BackupState.Completed);
    // A keyspace's entry, whose config script-based NFS deletes use.
    BackupTableParams info = backup.getBackupInfo();
    BackupTableParams keyspaceEntry = new BackupTableParams();
    keyspaceEntry.storageConfigUUID = s3StorageConfig.getConfigUUID();
    info.backupList = new ArrayList<>(List.of(keyspaceEntry));
    backup.setBackupInfo(info);
    backup.save();
    Backup incremental =
        ModelFactory.createBackup(
            defaultCustomer.getUuid(), UUID.randomUUID(), s3StorageConfig.getConfigUUID());
    incremental.transitionState(BackupState.Completed);
    incremental.setBaseBackupUUID(backup.getBackupUUID());
    incremental.save();
    DeleteBackupYb.Params params = new DeleteBackupYb.Params();
    params.backupUUID = backup.getBackupUUID();
    params.customerUUID = defaultCustomer.getUuid();
    params.storageConfigUUID = override.getConfigUUID();
    DeleteBackupYb deleteBackupTask = AbstractTaskBase.createTask(DeleteBackupYb.class);
    deleteBackupTask.initialize(params);
    deleteBackupTask.run();

    verify(mockBackupHelper)
        .validateStorageConfigOnBackup(
            argThat(config -> config.getConfigUUID().equals(override.getConfigUUID())),
            any(Backup.class));
    for (Backup queued : new Backup[] {backup, incremental}) {
      queued.refresh();
      assertEquals(BackupState.QueuedForDeletion, queued.getState());
      assertEquals(override.getConfigUUID(), queued.getStorageConfigUUID());
      assertEquals(override.getConfigUUID(), queued.getBackupInfo().storageConfigUUID);
    }
    assertEquals(
        override.getConfigUUID(), backup.getBackupInfo().backupList.get(0).storageConfigUUID);
  }

  @Test
  public void testMissingOverrideStorageConfigLeavesTheBackupsConfig() {
    backup.transitionState(BackupState.Completed);
    DeleteBackupYb.Params params = new DeleteBackupYb.Params();
    params.backupUUID = backup.getBackupUUID();
    params.customerUUID = defaultCustomer.getUuid();
    params.storageConfigUUID = UUID.randomUUID();
    DeleteBackupYb deleteBackupTask = AbstractTaskBase.createTask(DeleteBackupYb.class);
    deleteBackupTask.initialize(params);
    assertThrows(RuntimeException.class, deleteBackupTask::run);
    backup.refresh();
    assertEquals(BackupState.FailedToDelete, backup.getState());
    assertEquals(s3StorageConfig.getConfigUUID(), backup.getStorageConfigUUID());
  }

  @Test
  public void testOverrideIsNotRecordedInABackupTheTaskDoesNotQueue() {
    CustomerConfig override = ModelFactory.createS3StorageConfig(defaultCustomer, "TEST3");
    backup.transitionState(BackupState.Completed);
    // Already queued for forced deletion, which has no transition to QueuedForDeletion.
    Backup forced =
        ModelFactory.createBackup(
            defaultCustomer.getUuid(), UUID.randomUUID(), s3StorageConfig.getConfigUUID());
    forced.setBaseBackupUUID(backup.getBackupUUID());
    forced.setState(BackupState.QueuedForForcedDeletion);
    forced.save();
    DeleteBackupYb.Params params = new DeleteBackupYb.Params();
    params.backupUUID = backup.getBackupUUID();
    params.customerUUID = defaultCustomer.getUuid();
    params.storageConfigUUID = override.getConfigUUID();
    DeleteBackupYb deleteBackupTask = AbstractTaskBase.createTask(DeleteBackupYb.class);
    deleteBackupTask.initialize(params);
    deleteBackupTask.run();

    backup.refresh();
    assertEquals(override.getConfigUUID(), backup.getStorageConfigUUID());
    forced.refresh();
    assertEquals(BackupState.QueuedForForcedDeletion, forced.getState());
    assertEquals(s3StorageConfig.getConfigUUID(), forced.getStorageConfigUUID());
  }

  @Test
  public void testOverrideIsRecordedInABackupAnEarlierDeleteQueued() {
    CustomerConfig override = ModelFactory.createS3StorageConfig(defaultCustomer, "TEST4");
    backup.transitionState(BackupState.Completed);
    // A failed incremental backup a v1 delete already queued, with the old config.
    Backup queued =
        ModelFactory.createBackup(
            defaultCustomer.getUuid(), UUID.randomUUID(), s3StorageConfig.getConfigUUID());
    queued.setBaseBackupUUID(backup.getBackupUUID());
    queued.setState(BackupState.QueuedForDeletion);
    queued.save();
    DeleteBackupYb.Params params = new DeleteBackupYb.Params();
    params.backupUUID = backup.getBackupUUID();
    params.customerUUID = defaultCustomer.getUuid();
    params.storageConfigUUID = override.getConfigUUID();
    DeleteBackupYb deleteBackupTask = AbstractTaskBase.createTask(DeleteBackupYb.class);
    deleteBackupTask.initialize(params);
    deleteBackupTask.run();

    queued.refresh();
    assertEquals(BackupState.QueuedForDeletion, queued.getState());
    assertEquals(override.getConfigUUID(), queued.getStorageConfigUUID());
  }
}
