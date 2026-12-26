// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.common.alerts;

import static org.junit.Assert.assertEquals;
import static org.junit.Assert.assertTrue;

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
import java.io.File;
import java.io.IOException;
import java.io.InputStream;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.util.List;
import java.util.Map;
import java.util.regex.Matcher;
import java.util.regex.Pattern;
import org.apache.commons.io.IOUtils;
import org.junit.Assume;
import org.junit.Before;
import org.junit.Test;
import org.yaml.snakeyaml.Yaml;
import play.Environment;
import play.libs.Json;

public class NodeOomKillsAlertTest extends FakeDBApplication {

  private static final Pattern NODE_LIST_QUERY = Pattern.compile("query \"(.*?)\" }}");

  private Customer customer;
  private Universe universe;

  @Before
  public void setUp() {
    customer = ModelFactory.testCustomer();
    universe = ModelFactory.createUniverse(customer.getId());
  }

  @Test
  public void testFallsBackToVmstatPerNode() throws Exception {
    try {
      new ProcessBuilder("promtool", "--version").start().waitFor();
    } catch (IOException e) {
      Assume.assumeTrue("promtool is not on PATH", false);
    }
    Map<String, Object> rule = renderRule();
    String uuid = universe.getUniverseUUID().toString();
    Matcher nodeList = NODE_LIST_QUERY.matcher(nodeListLabel(rule));
    assertTrue(nodeList.find());
    String nodeListQuery = nodeList.group(1).replace("{{ $labels.universe_uuid }}", uuid);

    ObjectNode test = Json.newObject().put("interval", "1m");
    ArrayNode series = test.putArray("input_series");
    // The threshold is "more than 1". Counters step at 15m. The queries run between
    // samples, so that increase() extrapolates.
    // The journal count wins over vmstat, whether it is above the threshold or not.
    series(series, "yb_node_oom_kills_10min", uuid, "journal-high", "5x30");
    series(series, "node_vmstat_oom_kill", uuid, "journal-high", "7x30");
    series(series, "yb_node_oom_kills_10min", uuid, "journal-zero", "0x30");
    series(series, "node_vmstat_oom_kill", uuid, "journal-zero", "7x14 17x15");
    // Without the journal count, vmstat decides.
    series(series, "node_vmstat_oom_kill", uuid, "vmstat-high", "7x14 11x15");
    series(series, "node_vmstat_oom_kill", uuid, "vmstat-at-threshold", "7x14 8x15");
    series(series, "node_vmstat_oom_kill", uuid, "vmstat-old-kills", "7x30");

    ArrayNode exprs = test.putArray("promql_expr_test");
    ObjectNode alert =
        exprs.addObject().put("expr", (String) rule.get("expr")).put("eval_time", "20m30s");
    alert
        .putArray("exp_samples")
        .addObject()
        .put("labels", "{universe_uuid=\"" + uuid + "\"}")
        .put("value", 2);
    ArrayNode nodes =
        exprs
            .addObject()
            .put("expr", nodeListQuery)
            .put("eval_time", "20m30s")
            .putArray("exp_samples");
    for (String node : List.of("journal-high", "vmstat-high")) {
      nodes
          .addObject()
          .put("labels", "{node_name=\"" + node + "\",universe_uuid=\"" + uuid + "\"}")
          .put("value", 1);
    }

    ObjectNode doc = Json.newObject();
    doc.putArray("rule_files");
    doc.put("evaluation_interval", "1m");
    doc.putArray("tests").add(test);
    File dir = Files.createTempDirectory("node-oom-kills-alert").toFile();
    File testFile = new File(dir, "node_oom_kills_alert_test.yml");
    Files.writeString(testFile.toPath(), Json.prettyPrint(doc), StandardCharsets.UTF_8);
    Process process =
        new ProcessBuilder("promtool", "test", "rules", testFile.getName())
            .directory(dir)
            .redirectErrorStream(true)
            .start();
    String output = IOUtils.toString(process.getInputStream(), StandardCharsets.UTF_8);
    assertEquals(output, 0, process.waitFor());
  }

  private static void series(
      ArrayNode series, String metric, String uuid, String node, String values) {
    // saved_name is only on the health check's metrics, so the label sets differ.
    String savedName = metric.startsWith("yb_") ? "saved_name=\"" + metric + "\"," : "";
    series
        .addObject()
        .put(
            "series",
            metric + "{" + savedName + "universe_uuid=\"" + uuid + "\",node_name=\"" + node + "\"}")
        .put("values", values);
  }

  // Renders the rule file the way SwamperHelper.writeAlertDefinition does.
  @SuppressWarnings("unchecked")
  private Map<String, Object> renderRule() throws IOException {
    AlertTemplate template = AlertTemplate.NODE_OOM_KILLS;
    AlertConfiguration configuration =
        ModelFactory.createAlertConfiguration(customer, universe, c -> c.setTemplate(template));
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
    String file = resource("alert/alert_definition_header.yml");
    file += substitutor.replace(resource("alert/alert_definition_rule.yml"));
    Map<String, Object> doc = new Yaml().load(file);
    Map<String, Object> group = ((List<Map<String, Object>>) doc.get("groups")).get(0);
    return ((List<Map<String, Object>>) group.get("rules")).get(0);
  }

  private String resource(String path) throws IOException {
    try (InputStream in = app.injector().instanceOf(Environment.class).resourceAsStream(path)) {
      return IOUtils.toString(in, StandardCharsets.UTF_8);
    }
  }

  @SuppressWarnings("unchecked")
  private static String nodeListLabel(Map<String, Object> rule) {
    return ((Map<String, String>) rule.get("labels")).get("affected_node_names");
  }
}
