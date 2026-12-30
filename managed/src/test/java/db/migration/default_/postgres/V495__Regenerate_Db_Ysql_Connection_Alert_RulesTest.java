// Copyright (c) YugabyteDB, Inc.

package db.migration.default_.postgres;

import static org.junit.Assert.assertFalse;
import static org.junit.Assert.assertTrue;

import com.yugabyte.yw.common.AlertTemplate;
import com.yugabyte.yw.common.FakeDBApplication;
import com.yugabyte.yw.common.ModelFactory;
import com.yugabyte.yw.models.AlertConfiguration;
import com.yugabyte.yw.models.AlertDefinition;
import com.yugabyte.yw.models.Customer;
import com.yugabyte.yw.models.Universe;
import com.yugabyte.yw.models.filters.AlertDefinitionFilter;
import io.ebean.DB;
import java.nio.charset.StandardCharsets;
import java.sql.Connection;
import java.sql.Statement;
import java.util.List;
import org.apache.commons.io.IOUtils;
import org.junit.Test;

public class V495__Regenerate_Db_Ysql_Connection_Alert_RulesTest extends FakeDBApplication {

  @Test
  public void testRegeneratesOnlyDbYsqlConnectionRules() throws Exception {
    Customer customer = ModelFactory.testCustomer();
    Universe universe = ModelFactory.createUniverse("u", customer.getId());
    AlertConfiguration ysql =
        ModelFactory.createAlertConfiguration(
            customer, universe, c -> c.setTemplate(AlertTemplate.DB_YSQL_CONNECTION));
    ModelFactory.createAlertDefinition(customer, universe, ysql);
    AlertConfiguration other = ModelFactory.createAlertConfiguration(customer, universe);
    ModelFactory.createAlertDefinition(customer, universe, other);
    DB.sqlUpdate("update alert_definition set config_written = true").execute();

    runMigration();

    List<AlertDefinition> ysqlDefinitions = definitions(ysql);
    assertFalse(ysqlDefinitions.isEmpty());
    assertTrue(ysqlDefinitions.stream().noneMatch(AlertDefinition::isConfigWritten));
    assertTrue(definitions(other).stream().allMatch(AlertDefinition::isConfigWritten));
  }

  private static List<AlertDefinition> definitions(AlertConfiguration configuration) {
    return AlertDefinition.createQueryByFilter(
            AlertDefinitionFilter.builder().configurationUuid(configuration.getUuid()).build())
        .findList();
  }

  private static void runMigration() throws Exception {
    String sql =
        IOUtils.toString(
            V495__Regenerate_Db_Ysql_Connection_Alert_RulesTest.class
                .getClassLoader()
                .getResourceAsStream(
                    "db/migration/default_/postgres/"
                        + "V495__Regenerate_Db_Ysql_Connection_Alert_Rules.sql"),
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
