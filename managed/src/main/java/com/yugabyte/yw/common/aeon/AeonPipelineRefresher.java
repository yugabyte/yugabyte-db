// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.common.aeon;

import com.google.common.annotations.VisibleForTesting;
import com.yugabyte.yw.commissioner.Commissioner;
import com.yugabyte.yw.commissioner.tasks.RegisterUniverseWithPACollector;
import com.yugabyte.yw.common.Util;
import com.yugabyte.yw.common.pa.PaRegistrationMode;
import com.yugabyte.yw.forms.UpgradeTaskParams;
import com.yugabyte.yw.models.AeonIntegration;
import com.yugabyte.yw.models.Customer;
import com.yugabyte.yw.models.CustomerTask;
import com.yugabyte.yw.models.Universe;
import com.yugabyte.yw.models.helpers.NodeDetails.NodeState;
import com.yugabyte.yw.models.helpers.TaskType;
import com.yugabyte.yw.models.helpers.aeon.AeonIngestKey;
import java.time.Clock;
import java.time.Duration;
import java.time.Instant;
import java.util.List;
import java.util.Map;
import java.util.Objects;
import java.util.UUID;
import java.util.concurrent.ConcurrentHashMap;
import javax.inject.Inject;
import javax.inject.Singleton;
import lombok.extern.slf4j.Slf4j;

/**
 * Brings the universes' own collectors up to date with their Aeon integration: once its key is
 * rotated or its scrape interval edited, a VM universe whose collectors run the Aeon pipeline with
 * the old ones is registered again, which writes them anew, and a K8s universe gets the new key in
 * its collectors' Secret. The PA sync loop calls it once a tick for every integration, on the HA
 * leader.
 */
@Singleton
@Slf4j
public class AeonPipelineRefresher {

  /** How long a universe's refresh is left to finish, or fail, before another is submitted. */
  static final Duration RETRY_AFTER = Duration.ofMinutes(15);

  private final Commissioner commissioner;
  private final AeonMetricsExport aeonMetricsExport;
  private final AeonIntegrationService aeonIntegrationService;
  private final Clock clock;

  private final Map<UUID, Instant> lastSubmitted = new ConcurrentHashMap<>();

  @Inject
  public AeonPipelineRefresher(
      Commissioner commissioner,
      AeonMetricsExport aeonMetricsExport,
      AeonIntegrationService aeonIntegrationService) {
    this(commissioner, aeonMetricsExport, aeonIntegrationService, Clock.systemUTC());
  }

  @VisibleForTesting
  AeonPipelineRefresher(
      Commissioner commissioner,
      AeonMetricsExport aeonMetricsExport,
      AeonIntegrationService aeonIntegrationService,
      Clock clock) {
    this.commissioner = commissioner;
    this.aeonMetricsExport = aeonMetricsExport;
    this.aeonIntegrationService = aeonIntegrationService;
    this.clock = clock;
  }

  /** Submits a refresh for each universe using the integration whose collectors are behind it. */
  public void refresh(AeonIntegration integration) {
    for (Universe universe : aeonIntegrationService.universesUsing(integration)) {
      if (!isBehind(universe, integration) || universe.universeIsLocked()) {
        continue;
      }
      Instant now = clock.instant();
      Instant last = lastSubmitted.get(universe.getUniverseUUID());
      if (last != null && now.isBefore(last.plus(RETRY_AFTER))) {
        continue;
      }
      try {
        submit(universe, integration, now, taskName(universe, integration));
      } catch (RuntimeException e) {
        // Locked by a task that started since the check. The next tick tries again.
        log.warn(
            "Could not refresh the Aeon pipeline of universe {}", universe.getUniverseUUID(), e);
      }
    }
  }

  /**
   * The universes using the integration whose running collectors hold a key it has since replaced.
   * Until this refresher has given them the current one, the keys they hold stay valid. A universe
   * it skips does not count: a paused universe's nodes come back with the key they had, and the
   * first tick after they resume writes the current one.
   */
  public List<Universe> universesBehindOnKey(AeonIntegration integration) {
    UUID current = integration.currentKey().map(AeonIngestKey::getId).orElse(null);
    return aeonIntegrationService.universesUsing(integration).stream()
        .filter(
            u -> {
              UUID onNodes = u.getUniverseDetails().getAeonIngestKeyId();
              return onNodes != null && !onNodes.equals(current) && pipelineRuns(u);
            })
        .toList();
  }

  /**
   * Whether the universe's collectors run the pipeline with a key or interval the integration has
   * since replaced. On K8s only the key counts: it reaches the pods without a restart, while a new
   * interval waits for their next one. Without live servers there is nothing to write: a paused
   * universe's nodes resume with the key and interval they had, and count as behind from then on.
   */
  boolean isBehind(Universe universe, AeonIntegration integration) {
    if (!pipelineRuns(universe)) {
      return false;
    }
    if (Util.isKubernetesBasedUniverse(universe)) {
      return keyIsBehind(universe, integration);
    }
    return keyIsBehind(universe, integration)
        || !Objects.equals(
            integration.getMetricsScrapeIntervalSec(),
            universe.getUniverseDetails().getPaMetricsScrapeIntervalSec());
  }

  private static boolean keyIsBehind(Universe universe, AeonIntegration integration) {
    UUID currentKey = integration.currentKey().map(AeonIngestKey::getId).orElse(null);
    return !Objects.equals(currentKey, universe.getUniverseDetails().getAeonIngestKeyId());
  }

  /** How the task shows in the universe's task history: by what the nodes are behind on. */
  static String taskName(Universe universe, AeonIntegration integration) {
    return keyIsBehind(universe, integration)
        ? "Rotate Aeon Ingest Key For"
        : "Update Aeon Metrics Scrape Interval For";
  }

  private boolean pipelineRuns(Universe universe) {
    return aeonMetricsExport.isOn(universe) && hasLiveServers(universe);
  }

  private static boolean hasLiveServers(Universe universe) {
    return universe.getNodes().stream()
        .anyMatch(n -> n.state == NodeState.Live && (n.isMaster || n.isTserver));
  }

  private void submit(
      Universe universe, AeonIntegration integration, Instant now, String taskName) {
    Customer customer = Customer.get(universe.getCustomerId());
    UUID taskUuid;
    if (Util.isKubernetesBasedUniverse(universe)) {
      UpgradeTaskParams params = new UpgradeTaskParams();
      params.setUniverseUUID(universe.getUniverseUUID());
      params.expectedUniverseVersion = universe.getVersion();
      taskUuid = commissioner.submit(TaskType.KubernetesUpdateAeonIngestKey, params);
    } else {
      RegisterUniverseWithPACollector.Params params = new RegisterUniverseWithPACollector.Params();
      params.setUniverseUUID(universe.getUniverseUUID());
      params.customerUuid = customer.getUuid();
      params.paCollectorUuid = universe.getUniverseDetails().getPaCollectorUuid();
      params.mode = PaRegistrationMode.ONLINE;
      params.aeonIntegrationUuid = integration.getUuid();
      taskUuid = commissioner.submit(TaskType.RegisterUniverseWithPACollector, params);
    }
    // The task runs from here on, whatever happens below.
    lastSubmitted.put(universe.getUniverseUUID(), now);
    CustomerTask.create(
        customer,
        universe.getUniverseUUID(),
        taskUuid,
        CustomerTask.TargetType.Universe,
        CustomerTask.TaskType.RegisterWithPACollector,
        universe.getName(),
        taskName);
    log.info(
        "Submitted task {} to bring the Aeon pipeline of universe {} up to date with integration"
            + " {}",
        taskUuid,
        universe.getUniverseUUID(),
        integration.getUuid());
  }
}
