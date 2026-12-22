// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.common.aeon;

import com.yugabyte.yw.common.config.RuntimeConfGetter;
import com.yugabyte.yw.common.config.UniverseConfKeys;
import com.yugabyte.yw.models.AeonIntegration;
import com.yugabyte.yw.models.Customer;
import com.yugabyte.yw.models.Universe;
import com.yugabyte.yw.models.helpers.MetricCollectionLevel;
import java.util.Optional;
import java.util.UUID;
import javax.inject.Inject;
import javax.inject.Singleton;

/**
 * Which universes' DB-node collectors send their metrics to an Aeon integration, through the Aeon
 * pipeline the collector config generator adds.
 */
@Singleton
public class AeonMetricsExport {

  private final RuntimeConfGetter confGetter;

  @Inject
  public AeonMetricsExport(RuntimeConfGetter confGetter) {
    this.confGetter = confGetter;
  }

  /**
   * The integration a universe's DB nodes send their metrics to: the one it is registered with,
   * unless the integration is being deleted, has no key, or YBA itself collects no metrics from the
   * universe.
   */
  public Optional<AeonIntegration> integration(Universe universe) {
    UUID integrationUuid = universe.getUniverseDetails().getAeonIntegrationUuid();
    if (integrationUuid == null || !allowed(universe)) {
      return Optional.empty();
    }
    Customer customer = Customer.get(universe.getCustomerId());
    // Without a key, the pipeline could not send anything.
    return AeonIntegration.get(customer.getUuid(), integrationUuid)
        .filter(integration -> !integration.isDeleting() && integration.currentKey().isPresent());
  }

  /** Whether the universe's DB-node collectors run the Aeon pipeline. */
  public boolean isOn(Universe universe) {
    return integration(universe).isPresent();
  }

  /**
   * Whether the universe's nodes may run the Aeon pipeline once registered with an integration: YBA
   * collects the universe's metrics at all.
   */
  public boolean allowed(Universe universe) {
    return !collectionLevel(universe).isDisableCollection();
  }

  /** The level YBA's own Prometheus scrapes the universe at, so Aeon gets what YBA has. */
  public MetricCollectionLevel collectionLevel(Universe universe) {
    return MetricCollectionLevel.fromString(
        confGetter.getConfForScope(universe, UniverseConfKeys.metricsCollectionLevel));
  }
}
