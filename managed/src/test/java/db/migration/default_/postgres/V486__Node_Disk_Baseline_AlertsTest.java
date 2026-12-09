// Copyright (c) YugabyteDB, Inc.

package db.migration.default_.postgres;

import static org.junit.Assert.assertEquals;
import static org.junit.Assert.assertTrue;

import com.yugabyte.yw.commissioner.Common.CloudType;
import com.yugabyte.yw.common.AlertTemplate;
import com.yugabyte.yw.common.FakeDBApplication;
import com.yugabyte.yw.common.ModelFactory;
import com.yugabyte.yw.models.AlertConfiguration;
import com.yugabyte.yw.models.AlertConfiguration.Severity;
import com.yugabyte.yw.models.AlertDefinition;
import com.yugabyte.yw.models.Customer;
import com.yugabyte.yw.models.Universe;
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

public class V486__Node_Disk_Baseline_AlertsTest extends FakeDBApplication {

  @Test
  public void testConfigurationsPerCustomerWithDefinitionsOnVmUniversesOnly() throws Exception {
    Customer first = ModelFactory.testCustomer("first", "first@customer.com");
    Customer second = ModelFactory.testCustomer("second", "second@customer.com");
    Universe vm = ModelFactory.createUniverse("vm", first.getId());
    ModelFactory.createUniverse("k8s", first.getId(), CloudType.kubernetes);

    runMigration();

    for (AlertTemplate template :
        List.of(
            AlertTemplate.NODE_DISK_THROUGHPUT_BASELINE, AlertTemplate.NODE_DISK_IOPS_BASELINE)) {
      AlertConfiguration configuration = only(first, template);
      assertTrue(configuration.isActive());
      assertEquals(Integer.valueOf(600), configuration.getDurationSec());
      assertEquals(90D, configuration.getThresholds().get(Severity.WARNING).getThreshold(), 0);
      assertEquals(Set.of(vm.getUniverseUUID().toString()), universes(configuration));
      assertTrue(universes(only(second, template)).isEmpty());
    }
  }

  private static void runMigration() throws Exception {
    String sql =
        IOUtils.toString(
            V486__Node_Disk_Baseline_AlertsTest.class
                .getClassLoader()
                .getResourceAsStream(
                    "db/migration/default_/postgres/V486__Node_Disk_Baseline_Alerts.sql"),
            StandardCharsets.UTF_8);
    try (Connection connection = DB.getDefault().dataSource().getConnection();
        Statement statement = connection.createStatement()) {
      statement.execute(sql);
      if (!connection.getAutoCommit()) {
        connection.commit();
      }
    }
  }

  private static AlertConfiguration only(Customer customer, AlertTemplate template) {
    List<AlertConfiguration> found =
        AlertConfiguration.createQueryByFilter(
                AlertConfigurationFilter.builder()
                    .customerUuid(customer.getUuid())
                    .template(template)
                    .build())
            .findList();
    assertEquals(template.name(), 1, found.size());
    return found.get(0);
  }

  private static Set<String> universes(AlertConfiguration configuration) {
    return AlertDefinition.createQueryByFilter(
            AlertDefinitionFilter.builder().configurationUuid(configuration.getUuid()).build())
        .findList()
        .stream()
        .map(d -> d.getLabelValue(KnownAlertLabels.UNIVERSE_UUID))
        .collect(Collectors.toSet());
  }
}
