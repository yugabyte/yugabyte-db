// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.common.alerts;

import static org.junit.Assert.assertEquals;

import com.fasterxml.jackson.databind.node.ArrayNode;
import com.fasterxml.jackson.databind.node.ObjectNode;
import com.yugabyte.yw.common.AlertTemplate;
import com.yugabyte.yw.common.FakeDBApplication;
import com.yugabyte.yw.common.ModelFactory;
import com.yugabyte.yw.common.alerts.impl.AlertTemplateService;
import com.yugabyte.yw.common.config.RuntimeConfGetter;
import com.yugabyte.yw.models.AlertConfiguration;
import com.yugabyte.yw.models.AlertConfiguration.Severity;
import com.yugabyte.yw.models.AlertDefinition;
import com.yugabyte.yw.models.Customer;
import com.yugabyte.yw.models.Universe;
import com.yugabyte.yw.models.XClusterTableConfig.Status;
import java.io.File;
import java.io.IOException;
import java.io.InputStream;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.util.Date;
import org.apache.commons.io.IOUtils;
import org.junit.Assume;
import org.junit.Before;
import org.junit.Test;
import play.Environment;
import play.libs.Json;

public class XClusterTableNotReplicatingAlertTest extends FakeDBApplication {

  private Customer customer;
  private Universe universe;
  private ArrayNode tests;

  @Before
  public void setUp() {
    customer = ModelFactory.testCustomer();
    universe = ModelFactory.createUniverse(customer.getId());
    tests = Json.newArray();
  }

  @Test
  public void testFiresOnlyForTablesStuckOutsideRunning() throws Exception {
    try {
      new ProcessBuilder("promtool", "--version").start().waitFor();
    } catch (IOException e) {
      Assume.assumeTrue("promtool is not on PATH", false);
    }
    String running = value(Status.Running) + "x150";
    for (Status status :
        new Status[] {
          Status.UnableToFetch, Status.Updating, Status.Bootstrapping, Status.Validated
        }) {
      ObjectNode stuck =
          newTest(status + " for more than an hour", running, value(status) + "x150");
      expectFiring(stuck, "50m", false);
      expectFiring(stuck, "70m", true);
    }

    expectFiring(newTest("all tables are running", running, running), "140m", false);
    // Reported by XCLUSTER_CONFIG_TABLE_BAD_STATE.
    expectFiring(newTest("failed", running, value(Status.Failed) + "x150"), "140m", false);

    ObjectNode shortTime =
        newTest(
            "Validated for half an hour",
            running,
            value(Status.Validated) + "x30 " + value(Status.Running) + "x120");
    expectFiring(shortTime, "29m", false);
    expectFiring(shortTime, "140m", false);

    // While a task bootstraps tables, the xCluster config is Updating and YBA reports no status for
    // any of its tables.
    String duringTask = value(Status.Running) + "x5 _x120 " + value(Status.Running) + "x25";
    ObjectNode bootstrap =
        newTest(
            "two hour bootstrap",
            duringTask,
            value(Status.Bootstrapping) + "x5 _x120 " + value(Status.Running) + "x25");
    expectFiring(bootstrap, "70m", false);
    expectFiring(bootstrap, "120m", false);
    expectFiring(bootstrap, "145m", false);

    runPromtool();
  }

  private static String value(Status status) {
    return String.valueOf(status.getCode());
  }

  /** Two configs of the same source universe: one healthy, and one with the given table. */
  private ObjectNode newTest(String name, String healthyTable, String table) {
    ObjectNode test = tests.addObject().put("name", name).put("interval", "1m");
    ArrayNode series = test.putArray("input_series");
    addTable(series, "healthy", "table-1", healthyTable);
    addTable(series, "affected", "table-2", table);
    test.putArray("promql_expr_test");
    return test;
  }

  private void addTable(ArrayNode series, String config, String table, String values) {
    series
        .addObject()
        .put(
            "series",
            String.format(
                "ybp_xcluster_table_status{source_universe_uuid=\"%s\",xcluster_config_name=\"%s\","
                    + "table_uuid=\"%s\"}",
                universe.getUniverseUUID(), config, table))
        .put("values", values);
  }

  private static void expectFiring(ObjectNode test, String time, boolean firing) {
    ArrayNode samples =
        ((ArrayNode) test.get("promql_expr_test"))
            .addObject()
            .put("expr", "count by (affected_xcluster_configs) (ALERTS{alertstate=\"firing\"})")
            .put("eval_time", time)
            .putArray("exp_samples");
    if (firing) {
      samples.addObject().put("labels", "{affected_xcluster_configs=\"affected\"}").put("value", 1);
    }
  }

  private void runPromtool() throws Exception {
    File dir = Files.createTempDirectory("xcluster-table-alert").toFile();
    Files.writeString(new File(dir, "rules.yml").toPath(), renderRules(), StandardCharsets.UTF_8);
    ObjectNode doc = Json.newObject();
    doc.putArray("rule_files").add("rules.yml");
    doc.put("evaluation_interval", "1m");
    doc.set("tests", tests);
    File testFile = new File(dir, "rules_test.yml");
    Files.writeString(testFile.toPath(), Json.prettyPrint(doc), StandardCharsets.UTF_8);
    Process process =
        new ProcessBuilder("promtool", "test", "rules", testFile.getName())
            .directory(dir)
            .redirectErrorStream(true)
            .start();
    String output = IOUtils.toString(process.getInputStream(), StandardCharsets.UTF_8);
    assertEquals(output, 0, process.waitFor());
  }

  // Renders the rule file the way SwamperHelper.writeAlertDefinition does.
  private String renderRules() throws IOException {
    AlertTemplate template = AlertTemplate.XCLUSTER_TABLE_NOT_REPLICATING;
    AlertConfiguration configuration =
        app.injector()
            .instanceOf(AlertConfigurationService.class)
            .createConfigurationTemplate(customer, template)
            .getDefaultConfiguration();
    configuration.generateUUID().setCreateTime(new Date());
    configuration.save();
    AlertDefinition definition =
        ModelFactory.createAlertDefinition(customer, universe, configuration);
    AlertRuleTemplateSubstitutor substitutor =
        new AlertRuleTemplateSubstitutor(
            app.injector().instanceOf(RuntimeConfGetter.class),
            app.injector().instanceOf(AlertTemplateService.class).getTemplateDescription(template),
            configuration,
            definition,
            Severity.SEVERE,
            null);
    return resource("alert/alert_definition_header.yml")
        + substitutor.replace(resource("alert/alert_definition_rule.yml"));
  }

  private String resource(String path) throws IOException {
    try (InputStream in = app.injector().instanceOf(Environment.class).resourceAsStream(path)) {
      return IOUtils.toString(in, StandardCharsets.UTF_8);
    }
  }
}
