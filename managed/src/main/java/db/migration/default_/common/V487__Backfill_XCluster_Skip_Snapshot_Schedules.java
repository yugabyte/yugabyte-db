// Copyright (c) YugabyteDB, Inc.

package db.migration.default_.common;

import com.typesafe.config.ConfigException;
import com.typesafe.config.ConfigFactory;
import java.nio.charset.StandardCharsets;
import java.sql.Connection;
import java.sql.PreparedStatement;
import java.sql.ResultSet;
import java.sql.SQLException;
import java.util.Arrays;
import java.util.HashMap;
import java.util.Map;
import java.util.UUID;
import lombok.extern.slf4j.Slf4j;
import org.flywaydb.core.api.migration.BaseJavaMigration;
import org.flywaydb.core.api.migration.Context;

/**
 * Sets xcluster_config.skip_snapshot_schedules, added by V486, for the xCluster configs that exist
 * at upgrade time.
 *
 * <p>Before that column, the mode was not stored. Setting up a config read the
 * yb.xcluster.db_scoped.skip_snapshot_schedules runtime config of the target universe each time it
 * ran, and failover assumed that a config in automatic DDL mode with no PITR config had been set up
 * without snapshot schedules.
 *
 * <p>Having no PITR config is not enough to tell: a config whose setup failed or has not yet
 * reached the PITR creation has none either, and neither has a config that lost its PITR configs.
 * So a config is marked only if, in addition, the runtime config is currently enabled for its
 * target universe, which is what setting it up again would have read. With the runtime config left
 * at its default, no config is marked.
 *
 * <p>A config that was set up without snapshot schedules and whose runtime config was turned off
 * afterwards is therefore not marked. It needs PITR configs for failover; editing the PITR
 * parameters of the DR config creates them. Only the values in the runtime config tables are
 * visible here, not an override in the application config file.
 */
@Slf4j
public class V487__Backfill_XCluster_Skip_Snapshot_Schedules extends BaseJavaMigration {

  static final String SKIP_SNAPSHOT_SCHEDULES_PATH =
      "yb.xcluster.db_scoped.skip_snapshot_schedules";
  static final UUID GLOBAL_SCOPE_UUID = new UUID(0, 0);

  @Override
  public void migrate(Context context) throws SQLException {
    migrate(context.getConnection());
  }

  static void migrate(Connection connection) throws SQLException {
    Map<UUID, String> valueByScope = new HashMap<>();
    try (PreparedStatement select =
        connection.prepareStatement(
            "SELECT scope_uuid, value FROM runtime_config_entry WHERE path = ?")) {
      select.setString(1, SKIP_SNAPSHOT_SCHEDULES_PATH);
      try (ResultSet resultSet = select.executeQuery()) {
        while (resultSet.next()) {
          valueByScope.put(
              UUID.fromString(resultSet.getString("scope_uuid")),
              new String(resultSet.getBytes("value"), StandardCharsets.UTF_8));
        }
      }
    }

    // The configs that the old inference treated as set up without snapshot schedules.
    try (PreparedStatement select =
            connection.prepareStatement(
                "SELECT xc.uuid, xc.target_universe_uuid, c.uuid AS customer_uuid"
                    + " FROM xcluster_config xc"
                    + " LEFT JOIN universe u ON u.universe_uuid = xc.target_universe_uuid"
                    + " LEFT JOIN customer c ON c.id = u.customer_id"
                    + " WHERE xc.type = 'Db' AND xc.automatic_ddl_mode = TRUE"
                    + " AND NOT EXISTS"
                    + " (SELECT 1 FROM xcluster_pitr xp WHERE xp.xcluster_uuid = xc.uuid)");
        ResultSet resultSet = select.executeQuery();
        PreparedStatement update =
            connection.prepareStatement(
                "UPDATE xcluster_config SET skip_snapshot_schedules = TRUE WHERE uuid = ?::uuid")) {
      while (resultSet.next()) {
        String xClusterConfigUuid = resultSet.getString("uuid");
        if (isSkipSnapshotSchedulesEnabled(
            valueByScope,
            toUuid(resultSet.getString("target_universe_uuid")),
            toUuid(resultSet.getString("customer_uuid")))) {
          log.info(
              "Marking xCluster config {} as set up without PITR snapshot schedules",
              xClusterConfigUuid);
          update.setString(1, xClusterConfigUuid);
          update.execute();
        }
      }
    }
  }

  /**
   * Resolves the runtime config for a universe as the application does: the value set on the
   * universe wins over the one set on its customer, which wins over the global one. It is off by
   * default.
   *
   * @param valueByScope The values of the runtime config, by the uuid of the scope they are set on
   */
  static boolean isSkipSnapshotSchedulesEnabled(
      Map<UUID, String> valueByScope, UUID universeUuid, UUID customerUuid) {
    for (UUID scopeUuid : Arrays.asList(universeUuid, customerUuid, GLOBAL_SCOPE_UUID)) {
      String value = scopeUuid == null ? null : valueByScope.get(scopeUuid);
      if (value == null) {
        continue;
      }
      try {
        return ConfigFactory.parseString("key = " + value).getBoolean("key");
      } catch (ConfigException e) {
        log.warn(
            "Ignoring the value '{}' of {} in scope {}: {}",
            value,
            SKIP_SNAPSHOT_SCHEDULES_PATH,
            scopeUuid,
            e.getMessage());
        return false;
      }
    }
    return false;
  }

  private static UUID toUuid(String uuid) {
    return uuid == null ? null : UUID.fromString(uuid);
  }
}
