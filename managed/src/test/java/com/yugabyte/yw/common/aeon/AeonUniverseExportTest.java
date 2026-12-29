// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.common.aeon;

import static org.hamcrest.MatcherAssert.assertThat;
import static org.hamcrest.Matchers.containsInAnyOrder;
import static org.hamcrest.Matchers.containsString;
import static org.hamcrest.Matchers.equalTo;
import static org.hamcrest.Matchers.not;

import com.fasterxml.jackson.databind.JsonNode;
import com.fasterxml.jackson.databind.node.ObjectNode;
import com.yugabyte.yw.common.ApiUtils;
import com.yugabyte.yw.common.FakeDBApplication;
import com.yugabyte.yw.common.ModelFactory;
import com.yugabyte.yw.common.RedactingService;
import com.yugabyte.yw.common.config.GlobalConfKeys;
import com.yugabyte.yw.common.config.impl.SettableRuntimeConfigFactory;
import com.yugabyte.yw.common.gflags.SpecificGFlags;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams.UserIntent;
import com.yugabyte.yw.models.Customer;
import com.yugabyte.yw.models.CustomerTask;
import com.yugabyte.yw.models.Provider;
import com.yugabyte.yw.models.TaskInfo;
import com.yugabyte.yw.models.Universe;
import com.yugabyte.yw.models.helpers.TaskType;
import java.util.ArrayList;
import java.util.Iterator;
import java.util.List;
import java.util.Map;
import java.util.UUID;
import org.junit.Before;
import org.junit.Test;
import play.libs.Json;

public class AeonUniverseExportTest extends FakeDBApplication {

  private static final String SECRET = "s3cr3t-ldap-bind-password";

  private Customer customer;
  private Provider provider;
  private Universe universe;
  private AeonUniverseExport export;

  @Before
  public void setUp() {
    customer = ModelFactory.testCustomer();
    provider = ModelFactory.awsProvider(customer);
    UserIntent intent = ApiUtils.getDefaultUserIntent(provider);
    intent.specificGFlags =
        SpecificGFlags.construct(
            Map.of("ycql_ldap_bind_passwd", SECRET),
            Map.of(
                "ysql_hba_conf_csv",
                "host all all 0.0.0.0/0 ldap ldapserver=ldap.example.com ldapbindpasswd=" + SECRET,
                "ycql_ldap_bind_passwd",
                SECRET));
    intent.ysqlPassword = SECRET;
    intent.ycqlPassword = SECRET;
    universe = ModelFactory.createUniverse("aeon-export", customer.getId());
    universe =
        Universe.saveDetails(
            universe.getUniverseUUID(), ApiUtils.mockUniverseUpdater(intent, true /* masters */));
    // Set on every real universe; the fixture leaves it out.
    UUID universeUuid = universe.getUniverseUUID();
    universe =
        Universe.saveDetails(
            universeUuid, u -> u.getUniverseDetails().setUniverseUUID(universeUuid));
    export = app.injector().instanceOf(AeonUniverseExport.class);
  }

  @Test
  public void testDescribesTheUniverseAsYbmReadsIt() {
    ObjectNode registration = export.registration(universe);

    assertThat(registration.get("services").get(0).asText(), equalTo("PA_ONLINE"));
    JsonNode spec = registration.get("universe").get("spec");
    assertThat(spec.get("name").asText(), equalTo("aeon-export"));
    JsonNode cluster = spec.get("clusters").get(0);
    assertThat(cluster.get("cluster_type").asText(), equalTo("PRIMARY"));
    assertThat(cluster.get("num_nodes").asInt(), equalTo(3));
    assertThat(
        cluster.get("provider_spec").get("provider").asText(),
        equalTo(provider.getUuid().toString()));
    assertThat(cluster.get("node_spec").get("instance_type").asText(), equalTo("c3.xlarge"));
    JsonNode region =
        cluster.get("placement_spec").get("cloud_list").get(0).get("region_list").get(0);
    assertThat(region.get("code").asText(), equalTo("region-1"));
    assertThat(region.get("az_list").size(), equalTo(2));

    JsonNode info = registration.get("universe").get("info");
    assertThat(info.get("universe_uuid").asText(), equalTo(universe.getUniverseUUID().toString()));
    JsonNode node = info.get("node_details_set").get(0);
    assertThat(node.get("placement_uuid").asText(), equalTo(cluster.get("uuid").asText()));

    assertThat(registration.get("providers").size(), equalTo(1));
    assertThat(registration.get("providers").get(0).get("code").asText(), equalTo("aws"));
    JsonNode instanceType = registration.get("instance_types").get(0);
    assertThat(instanceType.get("name").asText(), equalTo("c3.xlarge"));
    assertThat(instanceType.get("num_cores").asDouble(), equalTo(10.0));
    assertThat(instanceType.get("memory_gib").asDouble(), equalTo(5.5));
  }

  /**
   * The universe goes out redacted as YBA's GET universe API returns it: no admin passwords and no
   * sensitive gflag values, here an LDAP bind password in a gflag and inside ysql_hba_conf_csv.
   */
  @Test
  public void testSendsTheUniverseRedactedAsTheApiReturnsIt() {
    ObjectNode registration = export.registration(universe);
    String sent = Json.stringify(registration);

    assertThat(sent, not(containsString(SECRET)));
    // Redacted in place, as the API does, so the rest of the gflag is still there.
    JsonNode gflags = registration.at("/universe/spec/clusters/0/gflags/tserver");
    assertThat(
        gflags.get("ysql_hba_conf_csv").asText(),
        equalTo("host all all 0.0.0.0/0 ldap ldapserver=ldap.example.com ldapbindpasswd=REDACTED"));
    assertThat(gflags.get("ycql_ldap_bind_passwd").asText(), equalTo("REDACTED"));
    assertThat(registration.at("/universe/spec/ysql/password").isMissingNode(), equalTo(true));
    assertThat(registration.at("/universe/spec/ycql/password").isMissingNode(), equalTo(true));
  }

  /** The push redacts gflags even where an operator turned that off for API responses. */
  @Test
  public void testRedactsGFlagsEvenWithApiRedactionOff() {
    app.injector()
        .instanceOf(SettableRuntimeConfigFactory.class)
        .globalRuntimeConf()
        .setValue(GlobalConfKeys.enableGFlagsSensitiveDataApiRedaction.getKey(), "false");
    assertThat(RedactingService.isGFlagsSensitiveDataApiRedactionEnabled(), equalTo(false));

    String sent = Json.stringify(export.registration(universe));

    assertThat(sent, not(containsString(SECRET)));
    assertThat(sent, containsString("ldapbindpasswd=REDACTED"));
  }

  @Test
  public void testCarriesTheUniversesTasks() {
    TaskInfo running = new TaskInfo(TaskType.EditUniverse, null);
    running.setTaskState(TaskInfo.State.Running);
    running.setTaskParams(Json.newObject().put("password", SECRET));
    running.setOwner("yba");
    running.save();
    CustomerTask.create(
        customer,
        universe.getUniverseUUID(),
        running.getUuid(),
        CustomerTask.TargetType.Universe,
        CustomerTask.TaskType.Update,
        universe.getName());

    JsonNode tasks = export.registration(universe).get("tasks");

    assertThat(tasks.size(), equalTo(1));
    JsonNode task = tasks.get(0);
    assertThat(task.get("uuid").asText(), equalTo(running.getUuid().toString()));
    assertThat(task.get("target_uuid").asText(), equalTo(universe.getUniverseUUID().toString()));
    assertThat(task.get("target").asText(), equalTo("Universe"));
    assertThat(task.get("type").asText(), equalTo("Update"));
    assertThat(task.get("status").asText(), equalTo("Running"));
    assertThat(
        fieldNamesList(task),
        containsInAnyOrder("uuid", "target_uuid", "target", "type", "status", "create_time"));
  }

  @Test
  public void testNamesEveryInstanceTypeOfTheNodeSpec() {
    JsonNode nodeSpec =
        Json.parse(
            "{\"instance_type\":\"a\",\"tserver\":{\"instance_type\":\"b\"},"
                + "\"master\":{\"instance_type\":\"c\"},"
                + "\"az_node_spec\":{\"az-1\":{\"instance_type\":\"d\","
                + "\"master\":{\"instance_type\":\"a\"}}}}");

    assertThat(
        AeonUniverseExport.instanceTypeCodes(nodeSpec), containsInAnyOrder("a", "b", "c", "d"));
  }

  private static List<String> fieldNamesList(JsonNode node) {
    List<String> names = new ArrayList<>();
    Iterator<String> it = node.fieldNames();
    it.forEachRemaining(names::add);
    return names;
  }
}
