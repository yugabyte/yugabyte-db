// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.common.alerts;

import static org.junit.Assert.assertEquals;
import static org.junit.Assert.assertTrue;

import com.fasterxml.jackson.databind.node.ArrayNode;
import com.fasterxml.jackson.databind.node.ObjectNode;
import com.yugabyte.yw.common.alerts.impl.AlertTemplateService.AlertTemplateDescription;
import com.yugabyte.yw.common.config.RuntimeConfGetter;
import com.yugabyte.yw.models.AlertConfiguration;
import com.yugabyte.yw.models.AlertConfiguration.Severity;
import com.yugabyte.yw.models.AlertDefinition;
import java.io.File;
import java.io.IOException;
import java.io.InputStream;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.util.List;
import java.util.Map;
import java.util.regex.Matcher;
import java.util.regex.Pattern;
import org.apache.commons.io.FileUtils;
import org.apache.commons.io.IOUtils;
import org.junit.Assume;
import org.yaml.snakeyaml.Yaml;
import play.Environment;
import play.libs.Json;

/** Renders alert rules and checks their PromQL with promtool, for alert query tests. */
final class AlertQueryTestUtil {

  private AlertQueryTestUtil() {}

  // Renders the rule file the way SwamperHelper.writeAlertDefinition does.
  @SuppressWarnings("unchecked")
  static Map<String, Object> renderRule(
      Environment environment,
      RuntimeConfGetter confGetter,
      AlertTemplateDescription description,
      AlertConfiguration configuration,
      AlertDefinition definition,
      Severity severity)
      throws IOException {
    AlertRuleTemplateSubstitutor substitutor =
        new AlertRuleTemplateSubstitutor(
            confGetter, description, configuration, definition, severity, null);
    String file = resource(environment, "alert/alert_definition_header.yml");
    file += substitutor.replace(resource(environment, "alert/alert_definition_rule.yml"));
    Map<String, Object> doc = new Yaml().load(file);
    Map<String, Object> group = ((List<Map<String, Object>>) doc.get("groups")).get(0);
    return ((List<Map<String, Object>>) group.get("rules")).get(0);
  }

  @SuppressWarnings("unchecked")
  static Map<String, String> labels(Map<String, Object> rule) {
    return (Map<String, String>) rule.get("labels");
  }

  @SuppressWarnings("unchecked")
  static String annotation(Map<String, Object> rule, String name) {
    return ((Map<String, String>) rule.get("annotations")).get(name);
  }

  // Returns the first `query "..."` template call after prefix in a rendered label or annotation.
  static String queryAfter(String prefix, String text) {
    Matcher matcher =
        Pattern.compile(Pattern.quote(prefix) + ".*?query \"(.*?)\" }}", Pattern.DOTALL)
            .matcher(text);
    assertTrue(text, matcher.find());
    return matcher.group(1);
  }

  static void assumePromtool() throws InterruptedException {
    try {
      new ProcessBuilder("promtool", "--version").start().waitFor();
    } catch (IOException e) {
      Assume.assumeNoException("promtool is not on PATH", e);
    }
  }

  static void assertQueryResult(
      String expr, Map<String, String> series, Map<String, Integer> expected) throws Exception {
    assertQueryResult(expr, series, expected, "15m");
  }

  // Checks the result of expr at evalTime with promtool against the expected labels and values.
  // series maps series selectors to values in promtool's notation, scraped every minute.
  static void assertQueryResult(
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
    File dir = Files.createTempDirectory("alert-query-test").toFile();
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

  private static String resource(Environment environment, String path) throws IOException {
    try (InputStream in = environment.resourceAsStream(path)) {
      return IOUtils.toString(in, StandardCharsets.UTF_8);
    }
  }
}
