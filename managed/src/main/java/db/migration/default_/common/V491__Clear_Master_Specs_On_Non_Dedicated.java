// Copyright (c) YugabyteDB, Inc.

package db.migration.default_.common;

import com.fasterxml.jackson.databind.JsonNode;
import com.fasterxml.jackson.databind.node.NullNode;
import com.fasterxml.jackson.databind.node.ObjectNode;
import com.yugabyte.yw.common.DeltaEvaluator;
import java.sql.Connection;
import java.sql.PreparedStatement;
import java.sql.ResultSet;
import java.sql.SQLException;
import java.sql.Statement;
import java.util.LinkedHashSet;
import java.util.List;
import java.util.Set;
import lombok.extern.slf4j.Slf4j;
import org.flywaydb.core.api.migration.BaseJavaMigration;
import org.flywaydb.core.api.migration.Context;
import play.libs.Json;

/**
 * Turning dedicated mode off used to leave master specs in the provider specs of the universe.
 * ProviderSpecification.validate now rejects them at every level on a non-dedicated cluster, and it
 * also runs on stored specs: for V1 responses, resize and proxy config updates.
 *
 * <p>This drops them from every copy that can be written back to the universe or validated again:
 * its details, the rollback checkpoint in state_transition_details, and the params of the task that
 * owns the universe, which is the only one that can be retried.
 */
@Slf4j
public class V491__Clear_Master_Specs_On_Non_Dedicated extends BaseJavaMigration {
  private static final String PROVIDER_SPECS = "providerSpecifications";
  private static final String MASTER_SPEC = "masterSpecification";
  private static final String DEDICATED_NODES = "dedicatedNodes";
  private static final String OLD_VALUE = "$oldValue";
  private static final String NEW_VALUE = "$newValue";

  @Override
  public void migrate(Context context) throws SQLException {
    migrate(context.getConnection());
  }

  static void migrate(Connection connection) throws SQLException {
    try (Statement select = connection.createStatement();
        ResultSet resultSet =
            select.executeQuery(
                "SELECT universe_uuid, universe_details_json, state_transition_details"
                    + " FROM universe");
        PreparedStatement updateDetails =
            connection.prepareStatement(
                "UPDATE universe SET universe_details_json = ? WHERE universe_uuid = ?::uuid");
        PreparedStatement updateTransition =
            connection.prepareStatement(
                "UPDATE universe SET state_transition_details = ?::json"
                    + " WHERE universe_uuid = ?::uuid");
        PreparedStatement selectTask =
            connection.prepareStatement("SELECT task_params FROM task_info WHERE uuid = ?::uuid");
        PreparedStatement updateTask =
            connection.prepareStatement(
                "UPDATE task_info SET task_params = ?::json WHERE uuid = ?::uuid")) {
      while (resultSet.next()) {
        String universeUUID = resultSet.getString("universe_uuid");
        String detailsString = resultSet.getString("universe_details_json");
        if (detailsString == null) {
          continue;
        }
        JsonNode details = Json.parse(detailsString);
        if (clearMasterSpecs(details)) {
          log.info("Universe {}: clearing master specs in universe details", universeUUID);
          execute(updateDetails, details, universeUUID);
        }
        String transition = resultSet.getString("state_transition_details");
        if (transition != null) {
          JsonNode transitionJson = Json.parse(transition);
          if (clearMasterSpecs(transitionJson)) {
            log.info(
                "Universe {}: clearing master specs in state transition details", universeUUID);
            execute(updateTransition, transitionJson, universeUUID);
          }
        }
        for (String taskUUID : owningTaskUuids(details)) {
          selectTask.setString(1, taskUUID);
          try (ResultSet task = selectTask.executeQuery()) {
            if (!task.next() || task.getString("task_params") == null) {
              continue;
            }
            JsonNode params = Json.parse(task.getString("task_params"));
            if (clearMasterSpecs(params)) {
              log.info("Universe {}: clearing master specs in task {}", universeUUID, taskUUID);
              execute(updateTask, params, taskUUID);
            }
          }
        }
      }
    }
  }

  private static void execute(PreparedStatement update, JsonNode json, String uuid)
      throws SQLException {
    update.setString(1, Json.stringify(json));
    update.setString(2, uuid);
    update.execute();
  }

  // Only the owning task can be retried (CustomerTaskManager.isTaskRetryable).
  private static Set<String> owningTaskUuids(JsonNode universeDetails) {
    Set<String> uuids = new LinkedHashSet<>();
    for (String field : List.of("updatingTaskUUID", "placementModificationTaskUuid")) {
      String uuid = universeDetails.path(field).asText(null);
      if (uuid != null) {
        uuids.add(uuid);
      }
    }
    return uuids;
  }

  /**
   * Clears the master specs of every non-dedicated user intent in the tree. In a checkpoint, an
   * intent whose dedicatedNodes changed is cleared only on its non-dedicated side. Rollback can
   * restore such an intent for a read replica, as it is refused only when the primary's
   * dedicatedNodes changed.
   */
  static boolean clearMasterSpecs(JsonNode node) {
    boolean cleared = false;
    if (node.has(PROVIDER_SPECS)) {
      JsonNode dedicatedNodes = node.path(DEDICATED_NODES);
      if (dedicatedNodes.isObject()) {
        cleared = clearNonDedicatedSide((ObjectNode) node, dedicatedNodes);
      } else if (!dedicatedNodes.asBoolean()) {
        cleared = removeMasterSpecs(node.get(PROVIDER_SPECS));
      }
    }
    for (JsonNode child : node) {
      cleared |= clearMasterSpecs(child);
    }
    return cleared;
  }

  // The two sides share the specs that didn't change, so they are split into one REPLACE delta.
  private static boolean clearNonDedicatedSide(ObjectNode intent, JsonNode dedicatedNodes) {
    JsonNode specs = intent.get(PROVIDER_SPECS);
    JsonNode oldSpecs = copyOrNull(DeltaEvaluator.generateOldValue(specs));
    JsonNode newSpecs = copyOrNull(DeltaEvaluator.generateNewValue(specs));
    boolean cleared = false;
    if (!dedicatedNodes.path(OLD_VALUE).asBoolean()) {
      cleared = removeMasterSpecs(oldSpecs);
    }
    if (!dedicatedNodes.path(NEW_VALUE).asBoolean()) {
      cleared |= removeMasterSpecs(newSpecs);
    }
    if (cleared) {
      ObjectNode delta = Json.newObject();
      delta.set(OLD_VALUE, oldSpecs);
      delta.set(NEW_VALUE, newSpecs);
      delta.put("$deltaType", "REPLACE");
      intent.set(PROVIDER_SPECS, delta);
    }
    return cleared;
  }

  // The generated values share nodes with the delta and with each other.
  private static JsonNode copyOrNull(JsonNode node) {
    return node == null ? NullNode.getInstance() : node.deepCopy();
  }

  // Keeps region and AZ entries that end up empty: they are valid, and removing array elements from
  // a checkpoint could break its deltas.
  private static boolean removeMasterSpecs(JsonNode node) {
    boolean removed = node instanceof ObjectNode && ((ObjectNode) node).remove(MASTER_SPEC) != null;
    for (JsonNode child : node) {
      removed |= removeMasterSpecs(child);
    }
    return removed;
  }
}
