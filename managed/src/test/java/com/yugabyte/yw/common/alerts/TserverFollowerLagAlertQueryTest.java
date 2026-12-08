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
import com.yugabyte.yw.models.AlertConfigurationThreshold;
import com.yugabyte.yw.models.AlertDefinition;
import com.yugabyte.yw.models.Customer;
import com.yugabyte.yw.models.Universe;
import com.yugabyte.yw.models.common.Condition;
import java.io.File;
import java.io.IOException;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.util.LinkedHashMap;
import java.util.Map;
import org.apache.commons.io.FileUtils;
import org.apache.commons.io.IOUtils;
import org.junit.Assume;
import org.junit.Before;
import org.junit.Test;
import play.libs.Json;

public class TserverFollowerLagAlertQueryTest extends FakeDBApplication {

  private Universe universe;
  private String query;

  @Before
  public void setUp() {
    Customer customer = ModelFactory.testCustomer();
    universe = ModelFactory.createUniverse("follower-lag", customer.getId());
    AlertTemplate template = AlertTemplate.TSERVER_FOLLOWER_LAG;
    AlertConfiguration configuration =
        ModelFactory.createAlertConfiguration(
            customer,
            universe,
            c ->
                c.setTemplate(template)
                    .setThresholds(
                        Map.of(
                            Severity.SEVERE,
                            new AlertConfigurationThreshold()
                                .setCondition(Condition.GREATER_THAN)
                                .setThreshold(90D))));
    AlertDefinition definition =
        ModelFactory.createAlertDefinition(customer, universe, configuration);
    query =
        app.injector()
            .instanceOf(AlertTemplateService.class)
            .getTemplateDescription(template)
            .getQueryWithThreshold(
                configuration,
                definition,
                Severity.SEVERE,
                app.injector().instanceOf(RuntimeConfGetter.class));
  }

  @Test
  public void testQueryTargetsTheUniverse() {
    assertTrue(query, query.contains("universe_uuid=\"" + universe.getUniverseUUID() + "\""));
    assertTrue(query, query.endsWith("> 90"));
  }

  @Test
  public void testQueryFiresOnlyForStuckFollowers() throws Exception {
    try {
      new ProcessBuilder("promtool", "--version").start().waitFor();
    } catch (IOException e) {
      Assume.assumeNoException("promtool is not on PATH", e);
    }
    // n1: stuck follower, lag grows 60s per 1m scrape. n2: healthy follower whose lag goes up
    // and down. n3: lag grows at half clock rate, below the threshold.
    Map<String, String> lagByNode = new LinkedHashMap<>();
    lagByNode.put("n2", "100 900 ".repeat(10).trim());
    lagByNode.put("n3", "0+30000x20");
    assertQueryResult(lagByNode, null);
    lagByNode.put("n1", "0+60000x20");
    assertQueryResult(lagByNode, 100);
  }

  // Checks the query result at 15m with promtool; a null value expects no result.
  private void assertQueryResult(Map<String, String> lagByNode, Integer value) throws Exception {
    String uuid = universe.getUniverseUUID().toString();
    ObjectNode test = Json.newObject().put("interval", "1m");
    ArrayNode input = test.putArray("input_series");
    lagByNode.forEach(
        (node, values) ->
            input
                .addObject()
                .put(
                    "series",
                    "follower_lag_ms{export_type=\"tserver_export\",universe_uuid=\""
                        + uuid
                        + "\",node_name=\""
                        + node
                        + "\",table_name=\"t\"}")
                .put("values", values));
    ObjectNode expr = test.putArray("promql_expr_test").addObject();
    expr.put("expr", query).put("eval_time", "15m");
    ArrayNode samples = expr.putArray("exp_samples");
    if (value != null) {
      samples.addObject().put("labels", "{universe_uuid=\"" + uuid + "\"}").put("value", value);
    }
    ObjectNode doc = Json.newObject();
    doc.putArray("rule_files");
    doc.put("evaluation_interval", "1m");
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
