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
import com.yugabyte.yw.models.AlertConfigurationThreshold;
import com.yugabyte.yw.models.AlertDefinition;
import com.yugabyte.yw.models.Customer;
import com.yugabyte.yw.models.Universe;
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

public class V491__Node_Memory_Available_Low_AlertTest extends FakeDBApplication {

  @Test
  public void testWarningAndSevereConfigurationWithDefinitionsOnVmUniversesOnly() throws Exception {
    Customer customer = ModelFactory.testCustomer();
    Universe vm = ModelFactory.createUniverse("vm", customer.getId());
    ModelFactory.createUniverse("k8s", customer.getId(), CloudType.kubernetes);

    runMigration();

    List<AlertConfiguration> configurations =
        AlertConfiguration.createQueryByFilter(
                AlertConfigurationFilter.builder()
                    .customerUuid(customer.getUuid())
                    .template(AlertTemplate.NODE_MEMORY_AVAILABLE_LOW)
                    .build())
            .findList();
    assertEquals(1, configurations.size());
    AlertConfiguration configuration = configurations.get(0);
    assertTrue(configuration.isActive());
    assertEquals(Integer.valueOf(120), configuration.getDurationSec());
    assertEquals(Unit.PERCENT, configuration.getThresholdUnit());
    assertEquals(Set.of(Severity.WARNING, Severity.SEVERE), configuration.getThresholds().keySet());
    AlertConfigurationThreshold warning = configuration.getThresholds().get(Severity.WARNING);
    assertEquals(Condition.LESS_THAN, warning.getCondition());
    assertEquals(15D, warning.getThreshold(), 0);
    AlertConfigurationThreshold severe = configuration.getThresholds().get(Severity.SEVERE);
    assertEquals(Condition.LESS_THAN, severe.getCondition());
    assertEquals(7D, severe.getThreshold(), 0);

    // Node memory on Kubernetes is the host's, not the pod's, so K8s universes get no definition.
    Set<String> universes =
        AlertDefinition.createQueryByFilter(
                AlertDefinitionFilter.builder().configurationUuid(configuration.getUuid()).build())
            .findList()
            .stream()
            .map(d -> d.getLabelValue(KnownAlertLabels.UNIVERSE_UUID))
            .collect(Collectors.toSet());
    assertEquals(Set.of(vm.getUniverseUUID().toString()), universes);
  }

  private static void runMigration() throws Exception {
    String sql =
        IOUtils.toString(
            V491__Node_Memory_Available_Low_AlertTest.class
                .getClassLoader()
                .getResourceAsStream(
                    "db/migration/default_/postgres/V491__Node_Memory_Available_Low_Alert.sql"),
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
