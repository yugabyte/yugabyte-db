// Copyright (c) YugabyteDB, Inc.

package db.migration.default_.postgres;

import static org.junit.Assert.assertEquals;

import com.yugabyte.yw.commissioner.Common.CloudType;
import com.yugabyte.yw.common.AlertTemplate;
import com.yugabyte.yw.common.FakeDBApplication;
import com.yugabyte.yw.common.ModelFactory;
import com.yugabyte.yw.models.AlertConfiguration;
import com.yugabyte.yw.models.AlertDefinition;
import com.yugabyte.yw.models.Customer;
import com.yugabyte.yw.models.Universe;
import com.yugabyte.yw.models.filters.AlertDefinitionFilter;
import com.yugabyte.yw.models.helpers.KnownAlertLabels;
import io.ebean.DB;
import java.nio.charset.StandardCharsets;
import java.sql.Connection;
import java.sql.Statement;
import java.util.List;
import java.util.Map;
import java.util.stream.Collectors;
import org.apache.commons.io.IOUtils;
import org.junit.Test;

public class V491__Oom_Kills_Alert_Vmstat_FallbackTest extends FakeDBApplication {

  @Test
  public void testLeavesKubernetesAndRegeneratesVm() throws Exception {
    Customer customer = ModelFactory.testCustomer();
    Universe k8s = ModelFactory.createUniverse("k8s", customer.getId(), CloudType.kubernetes);
    Universe vm = ModelFactory.createUniverse("vm", customer.getId());
    AlertConfiguration oom = configuration(customer, AlertTemplate.NODE_OOM_KILLS);
    AlertConfiguration other = configuration(customer, AlertTemplate.NODE_RESTART);
    for (AlertConfiguration configuration : List.of(oom, other)) {
      ModelFactory.createAlertDefinition(customer, k8s, configuration);
      ModelFactory.createAlertDefinition(customer, vm, configuration);
    }
    DB.sqlUpdate("update alert_definition set config_written = true").execute();

    runMigration();

    String k8sUuid = k8s.getUniverseUUID().toString();
    String vmUuid = vm.getUniverseUUID().toString();
    assertEquals(Map.of(vmUuid, false), configWrittenByUniverse(oom));
    assertEquals(Map.of(k8sUuid, true, vmUuid, true), configWrittenByUniverse(other));
  }

  private static AlertConfiguration configuration(Customer customer, AlertTemplate template) {
    return ModelFactory.createAlertConfiguration(customer, null, c -> c.setTemplate(template));
  }

  private static Map<String, Boolean> configWrittenByUniverse(AlertConfiguration configuration) {
    return AlertDefinition.createQueryByFilter(
            AlertDefinitionFilter.builder().configurationUuid(configuration.getUuid()).build())
        .findList()
        .stream()
        .collect(
            Collectors.toMap(
                d -> d.getLabelValue(KnownAlertLabels.UNIVERSE_UUID),
                AlertDefinition::isConfigWritten));
  }

  private static void runMigration() throws Exception {
    String sql =
        IOUtils.toString(
            V491__Oom_Kills_Alert_Vmstat_FallbackTest.class
                .getClassLoader()
                .getResourceAsStream(
                    "db/migration/default_/postgres/V491__Oom_Kills_Alert_Vmstat_Fallback.sql"),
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
