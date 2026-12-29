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
import com.yugabyte.yw.common.alerts.impl.AlertTemplateService.AlertTemplateDescription;
import com.yugabyte.yw.common.config.RuntimeConfGetter;
import com.yugabyte.yw.models.AlertConfiguration;
import com.yugabyte.yw.models.AlertConfiguration.Severity;
import com.yugabyte.yw.models.AlertConfigurationThreshold;
import com.yugabyte.yw.models.AlertDefinition;
import com.yugabyte.yw.models.Customer;
import com.yugabyte.yw.models.Universe;
import com.yugabyte.yw.models.common.Condition;
import java.io.File;
import java.io.IOException;
import java.io.InputStream;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.util.LinkedHashMap;
import java.util.List;
import java.util.Map;
import java.util.regex.Matcher;
import java.util.regex.Pattern;
import org.apache.commons.io.FileUtils;
import org.apache.commons.io.IOUtils;
import org.junit.Assume;
import org.junit.Before;
import org.junit.Test;
import org.yaml.snakeyaml.Yaml;
import play.Environment;
import play.libs.Json;

public class NodeMemoryAvailableAlertQueryTest extends FakeDBApplication {

  private static final long TOTAL_BYTES = 100_000_000L;

  private Universe universe;
  private AlertConfiguration configuration;
  private AlertDefinition definition;
  private AlertTemplateDescription description;
  private RuntimeConfGetter confGetter;

  @Before
  public void setUp() {
    Customer customer = ModelFactory.testCustomer();
    universe = ModelFactory.createUniverse("node-memory", customer.getId());
    configuration =
        ModelFactory.createAlertConfiguration(
            customer,
            universe,
            c ->
                c.setTemplate(AlertTemplate.NODE_MEMORY_AVAILABLE_LOW)
                    .setThresholds(
                        Map.of(
                            Severity.WARNING,
                            new AlertConfigurationThreshold()
                                .setCondition(Condition.LESS_THAN)
                                .setThreshold(15D),
                            Severity.SEVERE,
                            new AlertConfigurationThreshold()
                                .setCondition(Condition.LESS_THAN)
                                .setThreshold(7D))));
    definition = ModelFactory.createAlertDefinition(customer, universe, configuration);
    description =
        app.injector()
            .instanceOf(AlertTemplateService.class)
            .getTemplateDescription(AlertTemplate.NODE_MEMORY_AVAILABLE_LOW);
    confGetter = app.injector().instanceOf(RuntimeConfGetter.class);
  }

  @Test
  public void testQueryTargetsTheUniverse() {
    String query = query(Severity.SEVERE);
    assertTrue(query, query.contains("universe_uuid=\"" + uuid() + "\""));
    assertTrue(query, query.endsWith("< 7"));
    assertTrue(query(Severity.WARNING), query(Severity.WARNING).endsWith("< 15"));
  }

  @Test
  public void testQueryFiresForTheLowestNodeBelowThreshold() throws Exception {
    assumePromtool();
    // n1 has 10% available, n2 has 50%: only WARNING fires, with n1's value.
    Map<String, String> series = new LinkedHashMap<>();
    addNode(series, "n1", 10);
    addNode(series, "n2", 50);
    assertQueryResult(query(Severity.SEVERE), series, Map.of());
    assertQueryResult(
        query(Severity.WARNING), series, Map.of("{universe_uuid=\"" + uuid() + "\"}", 10));
    // n1 drops to 4%: SEVERE fires too.
    series.clear();
    addNode(series, "n1", 4);
    addNode(series, "n2", 50);
    assertQueryResult(
        query(Severity.SEVERE), series, Map.of("{universe_uuid=\"" + uuid() + "\"}", 4));
  }

  @Test
  public void testSummaryNamesMasterLeaderOnlyWhenItIsAffected() throws Exception {
    assumePromtool();
    String leaderQuery = masterLeaderQuery();
    Map<String, String> series = new LinkedHashMap<>();
    addNode(series, "n1", 4);
    addNode(series, "n2", 50);
    series.put(masterLeaderSeries("n1"), "1x20");
    series.put(masterLeaderSeries("n2"), "0x20");
    assertQueryResult(
        leaderQuery, series, Map.of("{node_name=\"n1\",universe_uuid=\"" + uuid() + "\"}", 4));
    // The leader moves to the healthy node: no affected node is the master leader.
    series.put(masterLeaderSeries("n1"), "0x20");
    series.put(masterLeaderSeries("n2"), "1x20");
    assertQueryResult(leaderQuery, series, Map.of());
  }

  @Test
  public void testNodeMustStayBelowThresholdForTwoMinutes() throws Exception {
    assumePromtool();
    // n1 has been at 4% since 13m, n2 dropped to 4% only at 15m: at 15m only n1 counts.
    Map<String, String> series = new LinkedHashMap<>();
    addNode(series, "n1", "50x12 4x7");
    addNode(series, "n2", "50x14 4x5");
    assertQueryResult(
        affectedNodesQuery(),
        series,
        Map.of("{node_name=\"n1\",universe_uuid=\"" + uuid() + "\"}", 4));
    series.clear();
    addNode(series, "n1", "50x14 4x5");
    assertQueryResult(query(Severity.SEVERE), series, Map.of());
  }

  @Test
  public void testNodeCrossingThresholdDoesNotChangeAffectedNodes() throws Exception {
    assumePromtool();
    // n1 stays at 5% while n2 moves between 6% and 8% every minute. The affected node list, a
    // label of the alert, must stay n1 so that the alert keeps its identity.
    Map<String, String> series = new LinkedHashMap<>();
    addNode(series, "n1", "5x20");
    StringBuilder oscillating = new StringBuilder();
    for (int i = 0; i <= 20; i++) {
      oscillating.append(i % 2 == 0 ? 6 : 8).append(' ');
    }
    addNode(series, "n2", oscillating.toString().trim());
    for (String evalTime : List.of("14m", "15m")) {
      assertQueryResult(
          affectedNodesQuery(),
          series,
          Map.of("{node_name=\"n1\",universe_uuid=\"" + uuid() + "\"}", 5),
          evalTime);
      assertQueryResult(
          query(Severity.SEVERE),
          series,
          Map.of("{universe_uuid=\"" + uuid() + "\"}", 5),
          evalTime);
    }
  }

  private String query(Severity severity) {
    return description.getQueryWithThreshold(configuration, definition, severity, confGetter);
  }

  private String masterLeaderQuery() throws IOException {
    @SuppressWarnings("unchecked")
    String summary = ((Map<String, String>) severeRule().get("annotations")).get("summary");
    return queryAfter("Master leader among affected nodes: ", summary);
  }

  private String affectedNodesQuery() throws IOException {
    @SuppressWarnings("unchecked")
    String label = ((Map<String, String>) severeRule().get("labels")).get("affected_node_names");
    return queryAfter("", label);
  }

  private static String queryAfter(String prefix, String text) {
    Matcher matcher =
        Pattern.compile(Pattern.quote(prefix) + ".*?query \"(.*?)\" }}", Pattern.DOTALL)
            .matcher(text);
    assertTrue(text, matcher.find());
    return matcher.group(1);
  }

  // Renders the SEVERE rule the way SwamperHelper.writeAlertDefinition does.
  @SuppressWarnings("unchecked")
  private Map<String, Object> severeRule() throws IOException {
    AlertRuleTemplateSubstitutor substitutor =
        new AlertRuleTemplateSubstitutor(
            confGetter, description, configuration, definition, Severity.SEVERE, null);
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

  private static void assumePromtool() throws InterruptedException {
    try {
      new ProcessBuilder("promtool", "--version").start().waitFor();
    } catch (IOException e) {
      Assume.assumeNoException("promtool is not on PATH", e);
    }
  }

  private String uuid() {
    return universe.getUniverseUUID().toString();
  }

  // Node exporter series carry saved_name, which the query must aggregate away.
  private void addNode(Map<String, String> series, String node, int availablePercent) {
    addNode(series, node, availablePercent + "x20");
  }

  // availablePercents is in promtool's series notation, in percent of MemTotal: "50x12 4x7".
  private void addNode(Map<String, String> series, String node, String availablePercents) {
    series.put(nodeMemorySeries("node_memory_MemTotal_bytes", node), TOTAL_BYTES + "x20");
    StringBuilder available = new StringBuilder();
    for (String token : availablePercents.split(" ")) {
      String[] parts = token.split("x");
      available.append(TOTAL_BYTES * Long.parseLong(parts[0]) / 100);
      if (parts.length > 1) {
        available.append('x').append(parts[1]);
      }
      available.append(' ');
    }
    series.put(
        nodeMemorySeries("node_memory_MemAvailable_bytes", node), available.toString().trim());
  }

  private String nodeMemorySeries(String metric, String node) {
    return metric
        + "{universe_uuid=\""
        + uuid()
        + "\",node_name=\""
        + node
        + "\",saved_name=\""
        + metric
        + "\"}";
  }

  private String masterLeaderSeries(String node) {
    return "yb_node_is_master_leader{universe_uuid=\"" + uuid() + "\",node_name=\"" + node + "\"}";
  }

  private void assertQueryResult(
      String expr, Map<String, String> series, Map<String, Integer> expected) throws Exception {
    assertQueryResult(expr, series, expected, "15m");
  }

  // Checks the result of expr at evalTime with promtool against the expected labels and values.
  private void assertQueryResult(
      String expr, Map<String, String> series, Map<String, Integer> expected, String evalTime)
      throws Exception {
    ObjectNode test = Json.newObject().put("interval", "1m");
    ArrayNode input = test.putArray("input_series");
    series.forEach((name, values) -> input.addObject().put("series", name).put("values", values));
    ObjectNode exprTest = test.putArray("promql_expr_test").addObject();
    exprTest.put("expr", expr).put("eval_time", evalTime);
    ArrayNode samples = exprTest.putArray("exp_samples");
    expected.forEach(
        (labels, value) -> samples.addObject().put("labels", labels).put("value", value));
    ObjectNode doc = Json.newObject();
    doc.putArray("tests").add(test);
    File dir = Files.createTempDirectory("node-memory-alert-query").toFile();
    try {
      File testFile = new File(dir, "alert_query_test.yml");
      Files.writeString(testFile.toPath(), Json.prettyPrint(doc), StandardCharsets.UTF_8);
      Process process =
          new ProcessBuilder("promtool", "test", "rules", testFile.getName())
              .directory(dir)
              .redirectErrorStream(true)
              .start();
      String output = IOUtils.toString(process.getInputStream(), StandardCharsets.UTF_8);
      assertEquals(output, 0, process.waitFor());
    } finally {
      FileUtils.deleteDirectory(dir);
    }
  }
}
