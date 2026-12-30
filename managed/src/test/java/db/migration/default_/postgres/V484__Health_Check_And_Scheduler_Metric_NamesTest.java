// Copyright (c) YugabyteDB, Inc.

package db.migration.default_.postgres;

import static org.junit.Assert.assertEquals;
import static org.junit.Assert.assertFalse;
import static org.junit.Assert.assertTrue;

import com.yugabyte.yw.common.AlertTemplate;
import com.yugabyte.yw.common.FakeDBApplication;
import com.yugabyte.yw.common.ModelFactory;
import com.yugabyte.yw.models.AlertConfiguration;
import com.yugabyte.yw.models.AlertDefinition;
import com.yugabyte.yw.models.Customer;
import com.yugabyte.yw.models.Universe;
import com.yugabyte.yw.models.filters.AlertConfigurationFilter;
import com.yugabyte.yw.models.filters.AlertDefinitionFilter;
import io.ebean.DB;
import java.nio.charset.StandardCharsets;
import java.sql.Connection;
import java.sql.Statement;
import java.util.List;
import org.apache.commons.io.IOUtils;
import org.junit.Test;

public class V484__Health_Check_And_Scheduler_Metric_NamesTest extends FakeDBApplication {

  @Test
  public void testRegeneratesOnlyTheRenamedMetricsAlerts() throws Exception {
    Customer customer = ModelFactory.testCustomer();
    Universe universe = ModelFactory.createUniverse("u", customer.getId());
    AlertConfiguration other = ModelFactory.createAlertConfiguration(customer, universe);
    ModelFactory.createAlertDefinition(customer, universe, other);
    runMigration("V480__Health_Check_And_Scheduler_Not_Running_Alerts.sql");
    DB.sqlUpdate("update alert_definition set config_written = true").execute();

    runMigration("V484__Health_Check_And_Scheduler_Metric_Names.sql");

    assertConfigWritten(customer, AlertTemplate.HEALTH_CHECK_NOT_RUNNING, false);
    assertConfigWritten(customer, AlertTemplate.YBA_SCHEDULER_NOT_RUNNING, false);
    assertTrue(definitions(other).stream().allMatch(AlertDefinition::isConfigWritten));
  }

  private static void assertConfigWritten(
      Customer customer, AlertTemplate template, boolean expected) {
    List<AlertConfiguration> configurations =
        AlertConfiguration.createQueryByFilter(
                AlertConfigurationFilter.builder()
                    .customerUuid(customer.getUuid())
                    .template(template)
                    .build())
            .findList();
    assertEquals(1, configurations.size());
    List<AlertDefinition> definitions = definitions(configurations.get(0));
    assertFalse(definitions.isEmpty());
    definitions.forEach(d -> assertEquals(template.name(), expected, d.isConfigWritten()));
  }

  private static List<AlertDefinition> definitions(AlertConfiguration configuration) {
    return AlertDefinition.createQueryByFilter(
            AlertDefinitionFilter.builder().configurationUuid(configuration.getUuid()).build())
        .findList();
  }

  private static void runMigration(String file) throws Exception {
    String sql =
        IOUtils.toString(
            V484__Health_Check_And_Scheduler_Metric_NamesTest.class
                .getClassLoader()
                .getResourceAsStream("db/migration/default_/postgres/" + file),
            StandardCharsets.UTF_8);
    try (Connection connection = DB.getDefault().dataSource().getConnection();
        Statement statement = connection.createStatement()) {
      statement.execute(sql);
      if (!connection.getAutoCommit()) {
        connection.commit();
      }
    }
  }
}
