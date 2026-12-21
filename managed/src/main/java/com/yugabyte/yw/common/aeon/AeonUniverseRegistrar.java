// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.common.aeon;

import com.google.common.annotations.VisibleForTesting;
import com.yugabyte.yw.models.AeonIntegration;
import com.yugabyte.yw.models.AeonRegisteredUniverse;
import com.yugabyte.yw.models.CustomerTask;
import com.yugabyte.yw.models.Universe;
import java.time.Clock;
import java.time.Duration;
import java.time.Instant;
import java.util.Collection;
import java.util.Comparator;
import java.util.Date;
import java.util.List;
import java.util.Map;
import java.util.Objects;
import java.util.UUID;
import java.util.concurrent.ConcurrentHashMap;
import java.util.function.Function;
import java.util.stream.Collectors;
import javax.inject.Inject;
import javax.inject.Singleton;
import lombok.extern.slf4j.Slf4j;

/**
 * Keeps YBM's view of the universes registered through each Aeon integration in line with YBA: a
 * universe that uses an integration is registered with YBM as an external cluster, and deregistered
 * once it stops using it or is deleted.
 *
 * <p>Run by the HA leader's sync loop. A universe is pushed again when it or its tasks change, and
 * at least every {@link #HEARTBEAT}, which is how YBM knows it is still connected. What was
 * registered is recorded in {@link AeonRegisteredUniverse}, so a deregistration that fails, or one
 * owed when YBA restarts, is retried on the next tick.
 */
@Slf4j
@Singleton
public class AeonUniverseRegistrar {

  /** How often an unchanged universe is pushed again. YBM marks it disconnected after a day. */
  static final Duration HEARTBEAT = Duration.ofHours(1);

  private final YbmServiceClient ybm;
  private final AeonUniverseExport export;
  private final Clock clock;

  /** What was last pushed for each universe, so an unchanged universe is not pushed every tick. */
  private final Map<UUID, Pushed> pushed = new ConcurrentHashMap<>();

  /** The integration, universe version and tasks a push described, and when it was made. */
  private record Pushed(UUID integrationUuid, int version, Object tasks, Instant at) {}

  @Inject
  public AeonUniverseRegistrar(YbmServiceClient ybm, AeonUniverseExport export) {
    this(ybm, export, Clock.systemUTC());
  }

  @VisibleForTesting
  AeonUniverseRegistrar(YbmServiceClient ybm, AeonUniverseExport export, Clock clock) {
    this.ybm = ybm;
    this.export = export;
    this.clock = clock;
  }

  /**
   * Deregisters what no longer uses its integration, then registers or refreshes what does.
   * Deregistering comes first so a universe moved to another integration is free to register there.
   *
   * @param errors what went wrong, by integration, added to without replacing an earlier error
   */
  public void sync(
      List<AeonIntegration> integrations,
      Collection<Universe> universes,
      Map<UUID, String> errors) {
    Map<UUID, Universe> universesByUuid =
        universes.stream()
            .collect(Collectors.toMap(Universe::getUniverseUUID, Function.identity(), (a, b) -> a));
    for (AeonIntegration integration : integrations) {
      deregisterUnused(integration, universesByUuid, errors);
    }
    for (AeonIntegration integration : integrations) {
      if (integration.isDeleting()) {
        continue;
      }
      for (Universe universe : universes) {
        if (integration.getUuid().equals(universe.getUniverseDetails().getAeonIntegrationUuid())) {
          registerIfDue(integration, universe, errors);
        }
      }
    }
  }

  private void deregisterUnused(
      AeonIntegration integration, Map<UUID, Universe> universes, Map<UUID, String> errors) {
    for (AeonRegisteredUniverse registered :
        AeonRegisteredUniverse.listFor(integration.getUuid())) {
      UUID universeUuid = registered.getUniverseUuid();
      Universe universe = universes.get(universeUuid);
      boolean inUse =
          !integration.isDeleting()
              && universe != null
              && integration
                  .getUuid()
                  .equals(universe.getUniverseDetails().getAeonIntegrationUuid());
      if (inUse) {
        continue;
      }
      try {
        ybm.deregister(
            integration.getYbmUrl(),
            integration.getServiceKey(),
            AeonIntegrationService.claims(integration),
            universeUuid);
        log.info(
            "Deregistered universe {} from Aeon integration {}",
            universeUuid,
            integration.getUuid());
      } catch (Exception e) {
        if (!integration.isDeleting()) {
          log.warn(
              "Failed to deregister universe {} from Aeon integration {}",
              universeUuid,
              integration.getUuid(),
              e);
          errors.putIfAbsent(
              integration.getUuid(),
              "Could not deregister universe "
                  + universeUuid
                  + " from YugabyteDB Aeon: "
                  + AeonIntegrationService.describe(e, integration));
          continue;
        }
        // Deleting the integration does not wait on YBM: a universe YBM stops hearing from is shown
        // disconnected, and removed after a week.
        log.warn(
            "Could not deregister universe {} from Aeon integration {}, which is being deleted;"
                + " YugabyteDB Aeon removes it once it stops hearing from it",
            universeUuid,
            integration.getUuid(),
            e);
      }
      registered.delete();
      pushed.remove(universeUuid);
    }
  }

  private void registerIfDue(
      AeonIntegration integration, Universe universe, Map<UUID, String> errors) {
    UUID universeUuid = universe.getUniverseUUID();
    AeonRegisteredUniverse registered = AeonRegisteredUniverse.get(universeUuid);
    if (registered != null && !registered.getIntegrationUuid().equals(integration.getUuid())) {
      // Still registered through the integration it used before; it moves once that is undone.
      return;
    }
    Instant now = clock.instant();
    Object tasks = taskState(universeUuid);
    Pushed last = pushed.get(universeUuid);
    if (registered != null
        && last != null
        && last.integrationUuid().equals(integration.getUuid())
        && last.version() == universe.getVersion()
        && Objects.equals(last.tasks(), tasks)
        && last.at().plus(HEARTBEAT).isAfter(now)) {
      return;
    }
    try {
      ybm.register(
          integration.getYbmUrl(),
          integration.getServiceKey(),
          AeonIntegrationService.claims(integration),
          universeUuid,
          export.registration(universe));
    } catch (Exception e) {
      log.warn(
          "Failed to register universe {} through Aeon integration {}",
          universeUuid,
          integration.getUuid(),
          e);
      errors.putIfAbsent(
          integration.getUuid(),
          "Could not register universe "
              + universe.getName()
              + " with YugabyteDB Aeon: "
              + AeonIntegrationService.describe(e, integration));
      return;
    }
    if (registered == null) {
      new AeonRegisteredUniverse()
          .setUniverseUuid(universeUuid)
          .setIntegrationUuid(integration.getUuid())
          .setRegisterTime(Date.from(now))
          .save();
      log.info(
          "Registered universe {} through Aeon integration {}",
          universeUuid,
          integration.getUuid());
    }
    pushed.put(universeUuid, new Pushed(integration.getUuid(), universe.getVersion(), tasks, now));
  }

  /**
   * What changes when the universe's tasks do: the ones running, and the latest one to finish. The
   * push itself carries more of them; this only tells when to push.
   */
  private static Object taskState(UUID universeUuid) {
    List<UUID> running =
        CustomerTask.findIncompleteByTargetUUID(universeUuid).stream()
            .map(CustomerTask::getTaskUUID)
            .sorted(Comparator.naturalOrder())
            .toList();
    CustomerTask lastFinished =
        CustomerTask.find
            .query()
            .where()
            .eq("targetUUID", universeUuid)
            .isNotNull("completionTime")
            .orderBy()
            .desc("completionTime")
            .setMaxRows(1)
            .findOne();
    return List.of(running, lastFinished == null ? "" : lastFinished.getTaskUUID());
  }
}
