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
import java.util.List;
import java.util.Map;
import java.util.stream.Collectors;
import java.util.stream.IntStream;
import org.apache.commons.io.IOUtils;
import org.junit.Assume;
import org.junit.Before;
import org.junit.Test;
import org.yaml.snakeyaml.Yaml;
import play.Environment;
import play.libs.Json;

public class XClusterTableNotReplicatingAlertTest extends FakeDBApplication {

  private Customer customer;
  private Universe universe;
  private ArrayNode tests;
  private String rules;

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
    rules = renderRules();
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

    // The table of the other config has short problems. They must not restart the hour of the table
    // that is stuck, nor resolve its alert.
    String problems =
        IntStream.range(0, 5)
            .mapToObj(i -> value(Status.Running) + "x19 " + value(Status.UnableToFetch) + "x9")
            .collect(Collectors.joining(" "));
    ObjectNode secondConfig =
        newTest("second config with short problems", problems, value(Status.Validated) + "x150");
    // Configs with more affected tables are listed first.
    addTable(
        (ArrayNode) secondConfig.get("input_series"),
        "affected",
        "table-3",
        value(Status.Validated) + "x150");
    expectFiring(secondConfig, "50m", false);
    for (String time : new String[] {"70m", "85m", "100m", "115m"}) {
      expectFiring(secondConfig, time, true);
    }
    expectSummary(secondConfig, "75m", 2, "affected");
    expectSummary(secondConfig, "82m", 3, "affected,healthy");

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
            .put("expr", "count(ALERTS{alertstate=\"firing\"})")
            .put("eval_time", time)
            .putArray("exp_samples");
    if (firing) {
      samples.addObject().put("labels", "{}").put("value", 1);
    }
  }

  @SuppressWarnings("unchecked")
  private void expectSummary(ObjectNode test, String time, int tables, String configs) {
    Map<String, Object> doc = new Yaml().load(rules);
    Map<String, Object> group = ((List<Map<String, Object>>) doc.get("groups")).get(0);
    Map<String, Object> rule = ((List<Map<String, Object>>) group.get("rules")).get(0);
    ObjectNode expected = test.withArray("alert_rule_test").addObject();
    expected.put("eval_time", time).put("alertname", (String) rule.get("alert"));
    ObjectNode alert = expected.putArray("exp_alerts").addObject();
    ObjectNode labels = (ObjectNode) Json.toJson(rule.get("labels"));
    alert.set(
        "exp_labels", labels.put("source_universe_uuid", universe.getUniverseUUID().toString()));
    ObjectNode annotations = (ObjectNode) Json.toJson(rule.get("annotations"));
    alert.set(
        "exp_annotations",
        annotations.put(
            "summary",
            String.format(
                "%d xCluster table(s) are not replicating for universe '%s'."
                    + " Affected XCluster configs: %s",
                tables, universe.getName(), configs)));
  }

  private void runPromtool() throws Exception {
    File dir = Files.createTempDirectory("xcluster-table-alert").toFile();
    Files.writeString(new File(dir, "rules.yml").toPath(), rules, StandardCharsets.UTF_8);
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
