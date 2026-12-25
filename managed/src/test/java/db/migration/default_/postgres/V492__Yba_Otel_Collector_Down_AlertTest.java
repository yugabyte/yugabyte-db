// Copyright (c) YugabyteDB, Inc.

package db.migration.default_.postgres;

import static org.junit.Assert.assertEquals;
import static org.junit.Assert.assertTrue;

import com.yugabyte.yw.common.AlertTemplate;
import com.yugabyte.yw.common.FakeDBApplication;
import com.yugabyte.yw.common.ModelFactory;
import com.yugabyte.yw.models.AlertConfiguration;
import com.yugabyte.yw.models.AlertConfiguration.Severity;
import com.yugabyte.yw.models.AlertDefinition;
import com.yugabyte.yw.models.Customer;
import com.yugabyte.yw.models.common.Condition;
import com.yugabyte.yw.models.common.Unit;
import com.yugabyte.yw.models.filters.AlertConfigurationFilter;
import com.yugabyte.yw.models.filters.AlertDefinitionFilter;
import com.yugabyte.yw.models.helpers.KnownAlertLabels;
import io.ebean.DB;
import java.nio.charset.StandardCharsets;
import java.sql.Connection;
import java.sql.Statement;
import java.util.List;
import java.util.Set;
import java.util.stream.Collectors;
import org.apache.commons.io.IOUtils;
import org.junit.Test;

public class V492__Yba_Otel_Collector_Down_AlertTest extends FakeDBApplication {

  @Test
  public void testSevereConfigurationWithACustomerDefinition() throws Exception {
    Customer customer = ModelFactory.testCustomer();

    runMigration();

    List<AlertConfiguration> configurations =
        AlertConfiguration.createQueryByFilter(
                AlertConfigurationFilter.builder()
                    .customerUuid(customer.getUuid())
                    .template(AlertTemplate.YBA_OTEL_COLLECTOR_DOWN)
                    .build())
            .findList();
    assertEquals(1, configurations.size());
    AlertConfiguration configuration = configurations.get(0);
    assertTrue(configuration.isActive());
    assertEquals(Integer.valueOf(600), configuration.getDurationSec());
    assertEquals(Unit.STATUS, configuration.getThresholdUnit());
    assertEquals(Set.of(Severity.SEVERE), configuration.getThresholds().keySet());
    assertEquals(
        Condition.LESS_THAN, configuration.getThresholds().get(Severity.SEVERE).getCondition());
    assertEquals(1D, configuration.getThresholds().get(Severity.SEVERE).getThreshold(), 0);
    assertEquals(
        Set.of(customer.getUuid().toString()),
        AlertDefinition.createQueryByFilter(
                AlertDefinitionFilter.builder().configurationUuid(configuration.getUuid()).build())
            .findList()
            .stream()
            .map(d -> d.getLabelValue(KnownAlertLabels.CUSTOMER_UUID))
            .collect(Collectors.toSet()));
  }

  private static void runMigration() throws Exception {
    String sql =
        IOUtils.toString(
            V492__Yba_Otel_Collector_Down_AlertTest.class
                .getClassLoader()
                .getResourceAsStream(
                    "db/migration/default_/postgres/V492__Yba_Otel_Collector_Down_Alert.sql"),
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
