// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.common.aeon;

import com.yugabyte.yw.common.KubernetesUtil;
import com.yugabyte.yw.common.Util;
import com.yugabyte.yw.common.config.RuntimeConfGetter;
import com.yugabyte.yw.common.config.UniverseConfKeys;
import com.yugabyte.yw.common.pa.PaRegistrationMode;
import com.yugabyte.yw.models.AeonIntegration;
import com.yugabyte.yw.models.Customer;
import com.yugabyte.yw.models.Universe;
import com.yugabyte.yw.models.helpers.MetricCollectionLevel;
import java.util.Objects;
import java.util.Optional;
import java.util.UUID;
import javax.annotation.Nullable;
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
   * collects the universe's metrics at all, and on K8s the chart mounts the collector's Secret as
   * files. The pipeline reads its key from that file, which kubelet refreshes when the key is
   * replaced; an env value would only change with a pod restart.
   */
  public boolean allowed(Universe universe) {
    if (collectionLevel(universe).isDisableCollection()) {
      return false;
    }
    return !Util.isKubernetesBasedUniverse(universe)
        || KubernetesUtil.isOtelSecretFilesSupported(
            universe.getUniverseDetails().getPrimaryCluster().userIntent.ybSoftwareVersion);
  }

  /**
   * The integration the universe's DB nodes would send their metrics to once registered as asked:
   * the integration named for online mode, if the universe may run the pipeline and the integration
   * has a key.
   */
  public Optional<AeonIntegration> integrationAfterRegistration(
      Universe universe, @Nullable PaRegistrationMode mode, @Nullable UUID aeonIntegrationUuid) {
    if (mode == null
        || !mode.requiresExportConfig()
        || aeonIntegrationUuid == null
        || !allowed(universe)) {
      return Optional.empty();
    }
    return AeonIntegration.get(
            Customer.get(universe.getCustomerId()).getUuid(), aeonIntegrationUuid)
        .filter(integration -> integration.currentKey().isPresent());
  }

  /**
   * Whether registering the universe as asked adds, removes or moves the Aeon pipeline on its
   * nodes. On K8s that takes a rolling restart of the pods.
   */
  public boolean registrationChangesPipeline(
      Universe universe, @Nullable PaRegistrationMode mode, @Nullable UUID aeonIntegrationUuid) {
    return !Objects.equals(
        integration(universe).map(AeonIntegration::getUuid),
        integrationAfterRegistration(universe, mode, aeonIntegrationUuid)
            .map(AeonIntegration::getUuid));
  }

  /** The level YBA's own Prometheus scrapes the universe at, so Aeon gets what YBA has. */
  public MetricCollectionLevel collectionLevel(Universe universe) {
    return MetricCollectionLevel.fromString(
        confGetter.getConfForScope(universe, UniverseConfKeys.metricsCollectionLevel));
  }
}
