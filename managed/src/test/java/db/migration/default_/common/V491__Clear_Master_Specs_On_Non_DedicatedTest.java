// Copyright (c) YugabyteDB, Inc.

package db.migration.default_.common;

import static org.junit.Assert.assertEquals;
import static org.junit.Assert.assertFalse;
import static org.junit.Assert.assertTrue;

import com.fasterxml.jackson.databind.JsonNode;
import com.yugabyte.yw.commissioner.Common.CloudType;
import com.yugabyte.yw.common.DeltaEvaluator;
import com.yugabyte.yw.common.FakeDBApplication;
import com.yugabyte.yw.common.ModelFactory;
import com.yugabyte.yw.common.NodeDetailsArrayComparator;
import com.yugabyte.yw.forms.HierarchicalNodesSpec;
import com.yugabyte.yw.forms.HierarchicalNodesSpec.NodeSpec;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams.ProviderSpecification;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams.UserIntent;
import com.yugabyte.yw.models.Customer;
import com.yugabyte.yw.models.TaskInfo;
import com.yugabyte.yw.models.Universe;
import com.yugabyte.yw.models.helpers.DeviceInfo;
import com.yugabyte.yw.models.helpers.StateTransitionDetails;
import com.yugabyte.yw.models.helpers.TaskType;
import io.ebean.DB;
import io.ebean.Transaction;
import java.sql.SQLException;
import java.util.ArrayList;
import java.util.List;
import java.util.UUID;
import org.junit.Test;
import play.libs.Json;

public class V491__Clear_Master_Specs_On_Non_DedicatedTest extends FakeDBApplication {

  @Test
  public void clearMasterSpecs_dedicatedOrNoProviderSpecs_noUpdate() {
    JsonNode dedicated = Json.toJson(intent(true));
    JsonNode before = dedicated.deepCopy();
    assertFalse(V491__Clear_Master_Specs_On_Non_Dedicated.clearMasterSpecs(dedicated));
    assertEquals(before, dedicated);

    JsonNode oldSchema = Json.toJson(new UserIntent());
    assertFalse(V491__Clear_Master_Specs_On_Non_Dedicated.clearMasterSpecs(oldSchema));
  }

  @Test
  public void clearMasterSpecs_dedicatedTurnedOnInCheckpoint_clearsOldSide() {
    assertOnlyNonDedicatedSideCleared(false, true);
  }

  @Test
  public void clearMasterSpecs_dedicatedTurnedOffInCheckpoint_clearsNewSide() {
    assertOnlyNonDedicatedSideCleared(true, false);
  }

  private static void assertOnlyNonDedicatedSideCleared(
      boolean oldDedicated, boolean newDedicated) {
    JsonNode oldIntent = Json.toJson(intent(oldDedicated));
    UserIntent target = Json.fromJson(oldIntent, UserIntent.class);
    target.dedicatedNodes = newDedicated;
    HierarchicalNodesSpec.RootNodesSpec root = target.providerSpecifications.get(0).getNodesSpecs();
    root.getTserverSpecification().setInstanceType("newTserverType");
    root.getMasterSpecification().setInstanceType("newMasterType");
    JsonNode newIntent = Json.toJson(target);
    JsonNode delta =
        DeltaEvaluator.buildDeltaJsonTree(oldIntent, newIntent, new NodeDetailsArrayComparator());

    assertTrue(V491__Clear_Master_Specs_On_Non_Dedicated.clearMasterSpecs(delta));

    assertIntent(oldIntent, DeltaEvaluator.generateOldValue(delta), oldDedicated);
    assertIntent(newIntent, DeltaEvaluator.generateNewValue(delta), newDedicated);
    assertFalse(V491__Clear_Master_Specs_On_Non_Dedicated.clearMasterSpecs(delta));
  }

  private static void assertIntent(JsonNode original, JsonNode migrated, boolean dedicated) {
    UserIntent expected = Json.fromJson(original, UserIntent.class);
    if (!dedicated) {
      expected.clearProviderMasterSpecifications();
    }
    UserIntent actual = Json.fromJson(migrated, UserIntent.class);
    assertEquals(dedicated, actual.dedicatedNodes);
    assertEquals(expected.providerSpecifications, actual.providerSpecifications);
    actual.providerSpecifications.forEach(s -> s.validate(dedicated, false));
  }

  @Test
  public void migrate_clearsEveryNonDedicatedCopy() throws SQLException {
    Customer customer = ModelFactory.testCustomer();
    UUID nonDedicated = createUniverse(customer, "v491-non-dedicated", false);
    UUID dedicated = createUniverse(customer, "v491-dedicated", true);

    Transaction transaction = DB.beginTransaction();
    try {
      V491__Clear_Master_Specs_On_Non_Dedicated.migrate(transaction.connection());
      DB.commitTransaction();
    } finally {
      DB.endTransaction();
    }

    assertCopies(nonDedicated, false);
    assertCopies(dedicated, true);
  }

  // Leaves the universe as a failed edit does: owned by the edit task and with its checkpoint.
  private static UUID createUniverse(Customer customer, String name, boolean dedicatedNodes) {
    UUID universeUUID =
        ModelFactory.createUniverse(name, customer.getId(), CloudType.aws).getUniverseUUID();
    Universe.saveDetails(
        universeUUID,
        u -> {
          UserIntent userIntent = u.getUniverseDetails().getPrimaryCluster().userIntent;
          userIntent.dedicatedNodes = dedicatedNodes;
          userIntent.providerSpecifications = intent(dedicatedNodes).providerSpecifications;
        });
    UniverseDefinitionTaskParams before =
        Universe.getOrBadRequest(universeUUID).getUniverseDetails();
    UniverseDefinitionTaskParams target =
        Json.fromJson(Json.toJson(before), UniverseDefinitionTaskParams.class);
    HierarchicalNodesSpec.RootNodesSpec targetRoot = rootSpec(target);
    targetRoot.getTserverSpecification().setInstanceType("newTserverType");
    targetRoot.getOrCreateDescendant("region").getMasterSpecification().setCgroupSize(2048);
    JsonNode delta =
        DeltaEvaluator.buildDeltaJsonTree(before, target, new NodeDetailsArrayComparator());
    TaskInfo task = new TaskInfo(TaskType.EditUniverse, null);
    task.setOwner("test");
    task.setTaskState(TaskInfo.State.Failure);
    task.setTaskParams(Json.toJson(target));
    task.save();
    Universe.saveDetails(
        universeUUID,
        u -> {
          u.getUniverseDetails().placementModificationTaskUuid = task.getUuid();
          u.setStateTransitionDetails(new StateTransitionDetails(true, delta));
        });
    return universeUUID;
  }

  private static UserIntent intent(boolean dedicatedNodes) {
    HierarchicalNodesSpec.RootNodesSpec root =
        HierarchicalNodesSpec.RootNodesSpec.builder()
            .tserverSpecification(nodeSpec("tserverType"))
            .masterSpecification(nodeSpec("masterType"))
            .build();
    HierarchicalNodesSpec.RegionNodesSpec region = root.getOrCreateDescendant("region");
    region.getOrCreateMasterSpec().setCgroupSize(1024);
    HierarchicalNodesSpec.AzNodesSpec az = region.getOrCreateDescendant("az");
    az.getOrCreateTserverSpec().setInstanceType("azTserverType");
    az.getOrCreateMasterSpec().setInstanceType("azMasterType");
    ProviderSpecification spec = new ProviderSpecification();
    spec.setProviderUUID(UUID.randomUUID());
    spec.setProviderType(CloudType.aws);
    spec.setNodesSpecs(root);
    UserIntent userIntent = new UserIntent();
    userIntent.dedicatedNodes = dedicatedNodes;
    userIntent.providerSpecifications = new ArrayList<>(List.of(spec));
    return userIntent;
  }

  private static NodeSpec nodeSpec(String instanceType) {
    return NodeSpec.builder().instanceType(instanceType).deviceInfo(new DeviceInfo()).build();
  }

  private static HierarchicalNodesSpec.RootNodesSpec rootSpec(
      UniverseDefinitionTaskParams details) {
    return details.getPrimaryCluster().userIntent.providerSpecifications.get(0).getNodesSpecs();
  }

  private static void assertCopies(UUID universeUUID, boolean hasMasterSpecs) {
    Universe universe = Universe.getOrBadRequest(universeUUID);
    UniverseDefinitionTaskParams details = universe.getUniverseDetails();
    StateTransitionDetails checkpoint = universe.getStateTransitionDetails();
    TaskInfo task = TaskInfo.getOrBadRequest(details.placementModificationTaskUuid);
    assertSpecs(details, "tserverType", hasMasterSpecs);
    assertSpecs(checkpoint.getBeforeUniverseDetails(), "tserverType", hasMasterSpecs);
    assertSpecs(checkpoint.getTargetUniverseDetails(), "newTserverType", hasMasterSpecs);
    assertSpecs(
        Json.fromJson(task.getTaskParams(), UniverseDefinitionTaskParams.class),
        "newTserverType",
        hasMasterSpecs);
  }

  private static void assertSpecs(
      UniverseDefinitionTaskParams details, String tserverType, boolean hasMasterSpecs) {
    HierarchicalNodesSpec.RootNodesSpec root = rootSpec(details);
    assertEquals(hasMasterSpecs, root.getMasterSpecification() != null);
    assertEquals(hasMasterSpecs, root.hasMasterOverrides());
    assertEquals(tserverType, root.getTserverSpecification().getInstanceType());
    assertEquals(
        "azTserverType",
        root.getOrCreateDescendant("region")
            .getOrCreateDescendant("az")
            .getTserverSpecification()
            .getInstanceType());
    // The specs that stay have to pass validation, as V1 responses run it.
    details
        .getPrimaryCluster()
        .userIntent
        .providerSpecifications
        .forEach(s -> s.validate(hasMasterSpecs, false));
    assertTrue(details.getPrimaryCluster().userIntent.dedicatedNodes == hasMasterSpecs);
  }
}
