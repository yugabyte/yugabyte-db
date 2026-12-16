// Copyright (c) YugabyteDB, Inc.

package db.migration.default_.common;

import static db.migration.default_.common.V487__Backfill_XCluster_Skip_Snapshot_Schedules.GLOBAL_SCOPE_UUID;
import static db.migration.default_.common.V487__Backfill_XCluster_Skip_Snapshot_Schedules.SKIP_SNAPSHOT_SCHEDULES_PATH;
import static db.migration.default_.common.V487__Backfill_XCluster_Skip_Snapshot_Schedules.isSkipSnapshotSchedulesEnabled;
import static org.junit.Assert.assertEquals;
import static org.junit.Assert.assertFalse;
import static org.junit.Assert.assertTrue;

import com.yugabyte.yw.common.FakeDBApplication;
import com.yugabyte.yw.common.ModelFactory;
import com.yugabyte.yw.common.config.UniverseConfKeys;
import com.yugabyte.yw.forms.CreatePitrConfigParams;
import com.yugabyte.yw.forms.DrConfigCreateForm.PitrParams;
import com.yugabyte.yw.forms.XClusterConfigCreateFormData.BootstrapParams.BootstrapBackupParams;
import com.yugabyte.yw.models.Customer;
import com.yugabyte.yw.models.DrConfig;
import com.yugabyte.yw.models.PitrConfig;
import com.yugabyte.yw.models.RuntimeConfigEntry;
import com.yugabyte.yw.models.Universe;
import com.yugabyte.yw.models.XClusterConfig;
import io.ebean.DB;
import io.ebean.Transaction;
import java.sql.SQLException;
import java.util.Map;
import java.util.Set;
import java.util.UUID;
import org.junit.Before;
import org.junit.Test;
import org.yb.CommonTypes.TableType;

public class V487__Backfill_XCluster_Skip_Snapshot_SchedulesTest extends FakeDBApplication {

  private static final String DB_NAME = "db1";

  private Customer customer;
  private Universe sourceUniverse;
  private Universe targetUniverse;
  private BootstrapBackupParams backupParams;
  private int drConfigCount;

  @Before
  public void setUp() {
    customer = ModelFactory.testCustomer();
    sourceUniverse = ModelFactory.createUniverse("source universe", customer.getId());
    targetUniverse = ModelFactory.createUniverse("target universe", customer.getId());
    backupParams = new BootstrapBackupParams();
    backupParams.storageConfigUUID =
        ModelFactory.createS3StorageConfig(customer, "v487-storage").getConfigUUID();
  }

  @Test
  public void pathMatchesRuntimeConfigKey() {
    assertEquals(
        UniverseConfKeys.skipXClusterSnapshotSchedules.getKey(), SKIP_SNAPSHOT_SCHEDULES_PATH);
  }

  @Test
  public void scopes_mostSpecificWins() {
    UUID universeUuid = UUID.randomUUID();
    UUID customerUuid = UUID.randomUUID();

    assertFalse(isSkipSnapshotSchedulesEnabled(Map.of(), universeUuid, customerUuid));
    assertTrue(
        isSkipSnapshotSchedulesEnabled(
            Map.of(GLOBAL_SCOPE_UUID, "true"), universeUuid, customerUuid));
    assertTrue(
        isSkipSnapshotSchedulesEnabled(
            Map.of(GLOBAL_SCOPE_UUID, "false", customerUuid, "true"), universeUuid, customerUuid));
    assertFalse(
        isSkipSnapshotSchedulesEnabled(
            Map.of(GLOBAL_SCOPE_UUID, "true", customerUuid, "true", universeUuid, "false"),
            universeUuid,
            customerUuid));
    // The target universe no longer exists.
    assertTrue(isSkipSnapshotSchedulesEnabled(Map.of(GLOBAL_SCOPE_UUID, "true"), null, null));
    // A value set on another universe does not apply.
    assertFalse(
        isSkipSnapshotSchedulesEnabled(
            Map.of(UUID.randomUUID(), "true"), universeUuid, customerUuid));
  }

  @Test
  public void values_parsedAsRuntimeConfigDoes() {
    UUID universeUuid = UUID.randomUUID();

    assertTrue(
        isSkipSnapshotSchedulesEnabled(Map.of(universeUuid, "\"true\""), universeUuid, null));
    assertTrue(isSkipSnapshotSchedulesEnabled(Map.of(universeUuid, "yes"), universeUuid, null));
    assertFalse(isSkipSnapshotSchedulesEnabled(Map.of(universeUuid, "no"), universeUuid, null));
    assertFalse(
        isSkipSnapshotSchedulesEnabled(
            Map.of(universeUuid, "not-a-boolean", GLOBAL_SCOPE_UUID, "true"), universeUuid, null));
  }

  @Test
  public void migrate_runtimeConfigNotSet_noConfigMarked() throws SQLException {
    // What a DR config looks like when its setup has not reached the PITR creation, or when it
    // lost its PITR configs.
    XClusterConfig withoutPitr = createDrXClusterConfig(true /* automaticDdlMode */);

    runMigration();

    assertFalse(isMarked(withoutPitr));
  }

  @Test
  public void migrate_runtimeConfigEnabledOnTarget_onlyConfigsWithoutPitrMarked()
      throws SQLException {
    XClusterConfig withoutPitr = createDrXClusterConfig(true /* automaticDdlMode */);
    XClusterConfig withPitr = createDrXClusterConfig(true /* automaticDdlMode */);
    addPitrConfig(withPitr);
    XClusterConfig notAutomaticDdlMode = createDrXClusterConfig(false /* automaticDdlMode */);
    // The runtime config is read on the target universe, which is the source of this config.
    XClusterConfig reversed =
        createDrXClusterConfig(targetUniverse, sourceUniverse, true /* automaticDdlMode */);
    RuntimeConfigEntry.upsert(targetUniverse, SKIP_SNAPSHOT_SCHEDULES_PATH, "true");

    runMigration();

    assertTrue(isMarked(withoutPitr));
    assertFalse(isMarked(withPitr));
    assertFalse(isMarked(notAutomaticDdlMode));
    assertFalse(isMarked(reversed));
  }

  @Test
  public void migrate_runtimeConfigEnabledOnCustomer_configMarked() throws SQLException {
    XClusterConfig withoutPitr = createDrXClusterConfig(true /* automaticDdlMode */);
    RuntimeConfigEntry.upsertGlobal(SKIP_SNAPSHOT_SCHEDULES_PATH, "false");
    RuntimeConfigEntry.upsert(customer, SKIP_SNAPSHOT_SCHEDULES_PATH, "true");

    runMigration();

    assertTrue(isMarked(withoutPitr));
  }

  @Test
  public void migrate_runtimeConfigDisabledOnTarget_configNotMarked() throws SQLException {
    XClusterConfig withoutPitr = createDrXClusterConfig(true /* automaticDdlMode */);
    RuntimeConfigEntry.upsertGlobal(SKIP_SNAPSHOT_SCHEDULES_PATH, "true");
    RuntimeConfigEntry.upsert(targetUniverse, SKIP_SNAPSHOT_SCHEDULES_PATH, "false");

    runMigration();

    assertFalse(isMarked(withoutPitr));
  }

  private XClusterConfig createDrXClusterConfig(boolean automaticDdlMode) {
    return createDrXClusterConfig(sourceUniverse, targetUniverse, automaticDdlMode);
  }

  /** Creates a db scoped DR config as it is before the migration: not marked. */
  private XClusterConfig createDrXClusterConfig(
      Universe source, Universe target, boolean automaticDdlMode) {
    DrConfig drConfig =
        DrConfig.create(
            "v487-dr-" + drConfigCount++,
            source.getUniverseUUID(),
            target.getUniverseUUID(),
            backupParams,
            new PitrParams(),
            Set.of(DB_NAME),
            automaticDdlMode,
            false /* skipSnapshotSchedules */);
    return drConfig.getActiveXClusterConfig();
  }

  private void addPitrConfig(XClusterConfig xClusterConfig) {
    CreatePitrConfigParams params = new CreatePitrConfigParams();
    params.setUniverseUUID(xClusterConfig.getTargetUniverseUUID());
    params.customerUUID = customer.getUuid();
    params.keyspaceName = DB_NAME;
    params.tableType = TableType.PGSQL_TABLE_TYPE;
    params.retentionPeriodInSeconds = 3600;
    params.intervalInSeconds = 600;
    params.createdForDr = true;
    xClusterConfig.addPitrConfig(PitrConfig.create(UUID.randomUUID(), params));
  }

  private static boolean isMarked(XClusterConfig xClusterConfig) {
    return XClusterConfig.getOrBadRequest(xClusterConfig.getUuid()).isSkipSnapshotSchedules();
  }

  private static void runMigration() throws SQLException {
    Transaction transaction = DB.beginTransaction();
    try {
      V487__Backfill_XCluster_Skip_Snapshot_Schedules.migrate(transaction.connection());
      DB.commitTransaction();
    } finally {
      DB.endTransaction();
    }
  }
}
