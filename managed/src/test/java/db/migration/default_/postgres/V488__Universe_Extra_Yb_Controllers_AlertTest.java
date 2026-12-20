// Copyright (c) YugabyteDB, Inc.

package db.migration.default_.postgres;

import static org.junit.Assert.assertEquals;
import static org.junit.Assert.assertTrue;

import com.yugabyte.yw.commissioner.Common.CloudType;
import com.yugabyte.yw.common.AlertTemplate;
import com.yugabyte.yw.common.FakeDBApplication;
import com.yugabyte.yw.common.ModelFactory;
import com.yugabyte.yw.common.alerts.impl.AlertTemplateService;
import com.yugabyte.yw.common.alerts.impl.AlertTemplateService.AlertTemplateDescription;
import com.yugabyte.yw.models.AlertConfiguration;
import com.yugabyte.yw.models.AlertConfiguration.Severity;
import com.yugabyte.yw.models.AlertConfigurationThreshold;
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

public class V488__Universe_Extra_Yb_Controllers_AlertTest extends FakeDBApplication {

  @Test
  public void testTemplateDefaultsWithDefinitionsOnVmUniversesOnly() throws Exception {
    Customer customer = ModelFactory.testCustomer();
    Universe vm = ModelFactory.createUniverse("vm", customer.getId());
    // The check doesn't run on Kubernetes, where YBC has its own container.
    ModelFactory.createUniverse("k8s", customer.getId(), CloudType.kubernetes);

    runMigration();

    List<AlertConfiguration> configurations =
        AlertConfiguration.createQueryByFilter(
                AlertConfigurationFilter.builder()
                    .customerUuid(customer.getUuid())
                    .template(AlertTemplate.UNIVERSE_EXTRA_YB_CONTROLLERS_RUNNING)
                    .build())
            .findList();
    assertEquals(1, configurations.size());
    AlertConfiguration configuration = configurations.get(0);

    // The migration repeats the template's defaults from alert_templates.yml, and
    // create_universe_alert_definitions finds the configuration by name: keep the two in step.
    AlertTemplateDescription template =
        app.injector()
            .instanceOf(AlertTemplateService.class)
            .getTemplateDescription(AlertTemplate.UNIVERSE_EXTRA_YB_CONTROLLERS_RUNNING);
    assertEquals(template.getName(), configuration.getName());
    assertEquals(template.getDescription(), configuration.getDescription());
    assertTrue(configuration.isActive());
    assertTrue(configuration.isDefaultDestination());
    assertEquals(Integer.valueOf(template.getDefaultDurationSec()), configuration.getDurationSec());
    assertEquals(template.getDefaultThresholdUnit(), configuration.getThresholdUnit());
    assertEquals(Set.of(Severity.SEVERE), configuration.getThresholds().keySet());
    AlertConfigurationThreshold severe = configuration.getThresholds().get(Severity.SEVERE);
    assertEquals(template.getDefaultThresholdCondition(), severe.getCondition());
    assertEquals(
        template.getDefaultThresholdMap().get(Severity.SEVERE).getThreshold(),
        severe.getThreshold(),
        0);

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
            V488__Universe_Extra_Yb_Controllers_AlertTest.class
                .getClassLoader()
                .getResourceAsStream(
                    "db/migration/default_/postgres/"
                        + "V488__Universe_Extra_Yb_Controllers_Alert.sql"),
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
