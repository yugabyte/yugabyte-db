// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.common.alerts;

import static com.yugabyte.yw.common.alerts.AlertQueryTestUtil.annotation;
import static com.yugabyte.yw.common.alerts.AlertQueryTestUtil.assertQueryResult;
import static com.yugabyte.yw.common.alerts.AlertQueryTestUtil.assumePromtool;
import static com.yugabyte.yw.common.alerts.AlertQueryTestUtil.labels;
import static com.yugabyte.yw.common.alerts.AlertQueryTestUtil.queryAfter;
import static com.yugabyte.yw.common.alerts.AlertQueryTestUtil.renderRule;
import static org.junit.Assert.assertTrue;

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
import java.io.IOException;
import java.util.LinkedHashMap;
import java.util.List;
import java.util.Map;
import org.junit.Before;
import org.junit.Test;
import play.Environment;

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

  @Test
  public void testFailedScrapeDoesNotResolveTheAlert() throws Exception {
    assumePromtool();
    // n1 stays at 4%, but the 15m scrape failed: both memory series get a stale marker.
    Map<String, String> series = new LinkedHashMap<>();
    addNode(series, "n1", "4x14 stale 4x4");
    assertQueryResult(
        query(Severity.SEVERE), series, Map.of("{universe_uuid=\"" + uuid() + "\"}", 4));
    assertQueryResult(
        affectedNodesQuery(),
        series,
        Map.of("{node_name=\"n1\",universe_uuid=\"" + uuid() + "\"}", 4));
  }

  @Test
  public void testNewSeriesNeedsAMinuteOfHistory() throws Exception {
    assumePromtool();
    // After a Prometheus restart or a node add, n1's first sample at 15m is low: not enough to
    // fire. From 13m on, it is.
    Map<String, String> series = new LinkedHashMap<>();
    addNode(series, "n1", "_x15 4x4");
    assertQueryResult(query(Severity.SEVERE), series, Map.of());
    assertQueryResult(affectedNodesQuery(), series, Map.of());
    series.clear();
    addNode(series, "n1", "_x13 4x6");
    assertQueryResult(
        query(Severity.SEVERE), series, Map.of("{universe_uuid=\"" + uuid() + "\"}", 4));
  }

  private String query(Severity severity) {
    return description.getQueryWithThreshold(configuration, definition, severity, confGetter);
  }

  private String masterLeaderQuery() throws IOException {
    return queryAfter("Master leader among affected nodes: ", annotation(severeRule(), "summary"));
  }

  private String affectedNodesQuery() throws IOException {
    return queryAfter("", labels(severeRule()).get("affected_node_names"));
  }

  private Map<String, Object> severeRule() throws IOException {
    return renderRule(
        app.injector().instanceOf(Environment.class),
        confGetter,
        description,
        configuration,
        definition,
        Severity.SEVERE);
  }

  private String uuid() {
    return universe.getUniverseUUID().toString();
  }

  // Node exporter series carry saved_name, which the query must aggregate away.
  private void addNode(Map<String, String> series, String node, int availablePercent) {
    addNode(series, node, availablePercent + "x20");
  }

  // availablePercents is in promtool's series notation, in percent of MemTotal: "50x12 4x7".
  // A missing sample (_) or a failed scrape (stale) applies to both memory series.
  private void addNode(Map<String, String> series, String node, String availablePercents) {
    StringBuilder total = new StringBuilder();
    StringBuilder available = new StringBuilder();
    for (String token : availablePercents.split(" ")) {
      String[] parts = token.split("x");
      if (parts[0].equals("_") || parts[0].equals("stale")) {
        total.append(parts[0]);
        available.append(parts[0]);
      } else {
        total.append(TOTAL_BYTES);
        available.append(TOTAL_BYTES * Long.parseLong(parts[0]) / 100);
      }
      if (parts.length > 1) {
        total.append('x').append(parts[1]);
        available.append('x').append(parts[1]);
      }
      total.append(' ');
      available.append(' ');
    }
    series.put(nodeMemorySeries("node_memory_MemTotal_bytes", node), total.toString().trim());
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
}
