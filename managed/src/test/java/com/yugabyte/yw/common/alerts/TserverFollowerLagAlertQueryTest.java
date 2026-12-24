// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.common.alerts;

import static org.junit.Assert.assertEquals;
import static org.junit.Assert.assertFalse;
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

public class TserverFollowerLagAlertQueryTest extends FakeDBApplication {

  private Universe universe;
  private AlertConfiguration configuration;
  private AlertDefinition definition;
  private AlertTemplateDescription description;
  private RuntimeConfGetter confGetter;
  private String query;

  @Before
  public void setUp() {
    Customer customer = ModelFactory.testCustomer();
    universe = ModelFactory.createUniverse("follower-lag", customer.getId());
    configuration =
        ModelFactory.createAlertConfiguration(
            customer,
            universe,
            c ->
                c.setTemplate(AlertTemplate.TSERVER_FOLLOWER_LAG)
                    .setThresholds(
                        Map.of(
                            Severity.SEVERE,
                            new AlertConfigurationThreshold()
                                .setCondition(Condition.GREATER_THAN)
                                .setThreshold(90D))));
    definition = ModelFactory.createAlertDefinition(customer, universe, configuration);
    description =
        app.injector()
            .instanceOf(AlertTemplateService.class)
            .getTemplateDescription(AlertTemplate.TSERVER_FOLLOWER_LAG);
    confGetter = app.injector().instanceOf(RuntimeConfGetter.class);
    query =
        description.getQueryWithThreshold(configuration, definition, Severity.SEVERE, confGetter);
  }

  @Test
  public void testQueryTargetsTheUniverse() {
    assertTrue(query, query.contains("universe_uuid=\"" + uuid() + "\""));
    assertTrue(query, query.endsWith("> 90"));
  }

  @Test
  public void testQueryFiresOnlyForStuckFollowers() throws Exception {
    assumePromtool();
    // n1: stuck follower, lag grows 60s per 1m scrape. n2: healthy follower whose lag goes up
    // and down. n3: lag grows at half clock rate, below the threshold.
    Map<String, String> series = new LinkedHashMap<>();
    series.put(lagSeries("n2", "t"), "100 900 ".repeat(10).trim());
    series.put(lagSeries("n3", "t"), "0+30000x20");
    assertQueryResult(query, series, Map.of());
    series.put(lagSeries("n1", "t"), "0+60000x20");
    assertQueryResult(query, series, Map.of("{universe_uuid=\"" + uuid() + "\"}", 100));
  }

  @Test
  public void testSummaryListsTopStuckTables() throws Exception {
    assumePromtool();
    Map<String, Object> rule = renderedRule();
    // A label would be part of the alert identity, so a change in the list would restart the
    // pending duration.
    assertFalse(rule.toString(), labels(rule).containsKey("top_lagging_table_names"));
    String summary = annotation(rule, "summary");
    // The summary also holds the affected_node_names query, so match after the table list title.
    Matcher matcher =
        Pattern.compile("Top lagging tables: .*?query \"(.*)\" }}", Pattern.DOTALL)
            .matcher(summary);
    assertTrue(summary, matcher.find());
    String tableQuery = matcher.group(1);
    // t1..t6 are stuck on n1 and start at i * 100s of lag. t0 has a large but flat lag on n2.
    // topk(5) drops t1, which has the smallest lag. promtool ignores the order of the result,
    // so sort_desc is not checked.
    Map<String, String> series = new LinkedHashMap<>();
    series.put(lagSeries("n2", "t0"), "5000000x20");
    Map<String, Integer> expected = new LinkedHashMap<>();
    for (int i = 1; i <= 6; i++) {
      series.put(lagSeries("n1", "t" + i), (i * 100000) + "+60000x20");
    }
    for (int i = 2; i <= 6; i++) {
      int lagAt15m = i * 100000 + 15 * 60000;
      expected.put(
          "{namespace_name=\"db\",table_name=\"t" + i + "\",universe_uuid=\"" + uuid() + "\"}",
          lagAt15m);
    }
    assertQueryResult(tableQuery, series, expected);
  }

  // Renders the rule file the way SwamperHelper.writeAlertDefinition does.
  @SuppressWarnings("unchecked")
  private Map<String, Object> renderedRule() throws IOException {
    AlertRuleTemplateSubstitutor substitutor =
        new AlertRuleTemplateSubstitutor(
            confGetter, description, configuration, definition, Severity.SEVERE, null);
    String file = resource("alert/alert_definition_header.yml");
    file += substitutor.replace(resource("alert/alert_definition_rule.yml"));
    Map<String, Object> doc = new Yaml().load(file);
    Map<String, Object> group = ((List<Map<String, Object>>) doc.get("groups")).get(0);
    return ((List<Map<String, Object>>) group.get("rules")).get(0);
  }

  @SuppressWarnings("unchecked")
  private static Map<String, String> labels(Map<String, Object> rule) {
    return (Map<String, String>) rule.get("labels");
  }

  @SuppressWarnings("unchecked")
  private static String annotation(Map<String, Object> rule, String name) {
    return ((Map<String, String>) rule.get("annotations")).get(name);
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

  private String lagSeries(String node, String table) {
    return "follower_lag_ms{export_type=\"tserver_export\",universe_uuid=\""
        + uuid()
        + "\",node_name=\""
        + node
        + "\",namespace_name=\"db\",table_name=\""
        + table
        + "\"}";
  }

  // Checks the result of expr at 15m with promtool against the expected labels and values.
  private void assertQueryResult(
      String expr, Map<String, String> series, Map<String, Integer> expected) throws Exception {
    ObjectNode test = Json.newObject().put("interval", "1m");
    ArrayNode input = test.putArray("input_series");
    series.forEach((name, values) -> input.addObject().put("series", name).put("values", values));
    ObjectNode exprTest = test.putArray("promql_expr_test").addObject();
    exprTest.put("expr", expr).put("eval_time", "15m");
    ArrayNode samples = exprTest.putArray("exp_samples");
    expected.forEach(
        (labels, value) -> samples.addObject().put("labels", labels).put("value", value));
    ObjectNode doc = Json.newObject();
    doc.putArray("tests").add(test);
    File dir = Files.createTempDirectory("follower-lag-alert-query").toFile();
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
