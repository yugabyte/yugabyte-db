// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.common.alerts;

import static com.yugabyte.yw.common.alerts.AlertQueryTestUtil.annotation;
import static com.yugabyte.yw.common.alerts.AlertQueryTestUtil.assertQueryResult;
import static com.yugabyte.yw.common.alerts.AlertQueryTestUtil.assumePromtool;
import static com.yugabyte.yw.common.alerts.AlertQueryTestUtil.labels;
import static com.yugabyte.yw.common.alerts.AlertQueryTestUtil.renderRule;
import static org.junit.Assert.assertFalse;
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
import java.util.Map;
import java.util.regex.Matcher;
import java.util.regex.Pattern;
import org.junit.Before;
import org.junit.Test;
import play.Environment;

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

  private Map<String, Object> renderedRule() throws IOException {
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

  private String lagSeries(String node, String table) {
    return "follower_lag_ms{export_type=\"tserver_export\",universe_uuid=\""
        + uuid()
        + "\",node_name=\""
        + node
        + "\",namespace_name=\"db\",table_name=\""
        + table
        + "\"}";
  }
}
