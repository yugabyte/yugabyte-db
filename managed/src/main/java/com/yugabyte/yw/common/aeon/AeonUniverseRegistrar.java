// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.common.aeon;

import com.google.common.annotations.VisibleForTesting;
import com.google.common.util.concurrent.Striped;
import com.yugabyte.yw.common.aeon.YbmServiceClient.PerfAdvisorStatus;
import com.yugabyte.yw.common.aeon.YbmServiceClient.YbmException;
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
import java.util.HashSet;
import java.util.List;
import java.util.Map;
import java.util.Objects;
import java.util.Set;
import java.util.UUID;
import java.util.concurrent.ConcurrentHashMap;
import java.util.concurrent.locks.Lock;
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
 * <p>The task that registers a universe in connected mode makes the first push, through {@link
 * #registerNow}, so that whatever YBM refuses fails that task. From then on the HA leader's sync
 * loop keeps the registration current: a universe is pushed again when it or its tasks change, and
 * at least every {@link #HEARTBEAT}, which is how YBM knows it is still connected. What was
 * registered is recorded in {@link AeonRegisteredUniverse}, so a deregistration that fails, or one
 * owed when YBA restarts or when the registering task fails after its push, is retried on the next
 * tick.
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

  /**
   * Held per universe while it is pushed, so the task registering a universe and the sync loop do
   * not push it at once: a sync loop push to the integration the universe is leaving could
   * otherwise land after the task deregistered it there.
   */
  private final Striped<Lock> universeLocks = Striped.lock(64);

  /**
   * The integration, universe version and tasks a push described, when it was made, and why YBM's
   * Perf Advisor could not take the universe, if it could not.
   */
  private record Pushed(
      UUID integrationUuid, int version, TaskState tasks, Instant at, String perfAdvisorError) {}

  /**
   * What changes when the universe's tasks do: the ones running, and the latest one to finish. The
   * push itself carries more of them; this only tells when to push.
   */
  record TaskState(List<UUID> running, UUID lastFinished) {
    static TaskState of(List<CustomerTask> tasks) {
      List<UUID> running =
          tasks.stream()
              .filter(task -> task.getCompletionTime() == null)
              .map(CustomerTask::getTaskUUID)
              .sorted(Comparator.naturalOrder())
              .toList();
      UUID lastFinished =
          tasks.stream()
              .filter(task -> task.getCompletionTime() != null)
              .max(Comparator.comparing(CustomerTask::getCompletionTime))
              .map(CustomerTask::getTaskUUID)
              .orElse(null);
      return new TaskState(running, lastFinished);
    }
  }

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
   * Registers the universe with YBM through the integration now, for the task that registers it in
   * connected mode. YBM hears of the universe before its collector starts sending YBM data, and
   * what YBM refuses fails the task, where the user sees it: a refused push, or a Perf Advisor that
   * cannot take the universe.
   *
   * <p>A universe still registered through another integration is deregistered from that one first.
   * The registration is recorded even when YBM's Perf Advisor turns the universe down, since YBM
   * itself has it: if the task fails, the universe never uses the integration, and the sync loop
   * deregisters it.
   *
   * @throws AeonRegistrationException with what YBM refused
   */
  public void registerNow(AeonIntegration integration, Universe universe) {
    Lock lock = universeLocks.get(universe.getUniverseUUID());
    lock.lock();
    try {
      doRegisterNow(integration, universe);
    } finally {
      lock.unlock();
    }
  }

  private void doRegisterNow(AeonIntegration integration, Universe universe) {
    UUID universeUuid = universe.getUniverseUUID();
    AeonRegisteredUniverse registered = AeonRegisteredUniverse.get(universeUuid);
    if (registered != null && !registered.getIntegrationUuid().equals(integration.getUuid())) {
      UUID previousUuid = registered.getIntegrationUuid();
      AeonIntegration previous =
          AeonIntegration.get(integration.getCustomerUUID(), previousUuid).orElse(null);
      if (previous != null) {
        try {
          ybm.deregister(
              previous.getYbmUrl(),
              previous.getServiceKey(),
              AeonIntegrationService.claims(previous),
              universeUuid);
        } catch (Exception e) {
          throw new AeonRegistrationException(
              "Could not deregister universe "
                  + universe.getName()
                  + " from the Aeon integration it used before: "
                  + AeonIntegrationService.describe(e, previous),
              e);
        }
      }
      registered.delete();
      pushed.remove(universeUuid);
      registered = null;
      log.info(
          "Deregistered universe {} from Aeon integration {} to move it to {}",
          universeUuid,
          previousUuid,
          integration.getUuid());
    }
    Instant now = clock.instant();
    TaskState tasks = taskState(universeUuid);
    PerfAdvisorStatus status;
    try {
      status = push(integration, universe);
    } catch (Exception e) {
      throw new AeonRegistrationException(
          "Could not register universe "
              + universe.getName()
              + " with YugabyteDB Aeon: "
              + AeonIntegrationService.describe(e, integration),
          e);
    }
    String perfAdvisorError = perfAdvisorError(status);
    recordPush(integration, universe, registered, tasks, now, perfAdvisorError);
    if (perfAdvisorError != null) {
      throw new AeonRegistrationException(
          "YugabyteDB Aeon registered universe "
              + universe.getName()
              + ", but its Perf Advisor cannot take it: "
              + perfAdvisorError,
          null);
    }
  }

  /** What YBM refused when a universe was registered through an Aeon integration. */
  public static class AeonRegistrationException extends RuntimeException {
    AeonRegistrationException(String message, Throwable cause) {
      super(message, cause);
    }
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
    Map<UUID, AeonIntegration> integrationsByUuid =
        integrations.stream()
            .collect(Collectors.toMap(AeonIntegration::getUuid, Function.identity(), (a, b) -> a));
    // Integrations whose YBM could not be reached this tick: each further call would only wait out
    // its timeout too, so the rest of their universes wait for the next tick.
    Set<UUID> unreachable = new HashSet<>();
    for (AeonIntegration integration : integrations) {
      deregisterUnused(integration, universesByUuid, errors, unreachable);
    }
    for (AeonIntegration integration : integrations) {
      if (integration.isDeleting()) {
        continue;
      }
      for (Universe universe : universes) {
        if (unreachable.contains(integration.getUuid())) {
          break;
        }
        if (integration.getUuid().equals(universe.getUniverseDetails().getAeonIntegrationUuid())) {
          registerIfDue(integration, universe, integrationsByUuid, errors, unreachable);
        }
      }
    }
  }

  /**
   * Whether a failed call means YBM could not be reached at all, rather than that it answered and
   * refused.
   */
  private static boolean isUnreachable(Exception e) {
    return !(e instanceof YbmException);
  }

  private void deregisterUnused(
      AeonIntegration integration,
      Map<UUID, Universe> universes,
      Map<UUID, String> errors,
      Set<UUID> unreachable) {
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
      if (!integration.isDeleting()
          && universe != null
          && universe.getUniverseDetails().updateInProgress) {
        // A task is changing the universe - possibly registering it here right now, through
        // registerNow. Whether it ends up using the integration is known once the task is done.
        continue;
      }
      if (unreachable.contains(integration.getUuid())) {
        if (!integration.isDeleting()) {
          continue;
        }
        // Deleting the integration does not wait on YBM; see below.
        registered.delete();
        pushed.remove(universeUuid);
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
        if (isUnreachable(e)) {
          unreachable.add(integration.getUuid());
        }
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
      AeonIntegration integration,
      Universe universe,
      Map<UUID, AeonIntegration> integrations,
      Map<UUID, String> errors,
      Set<UUID> unreachable) {
    Lock lock = universeLocks.get(universe.getUniverseUUID());
    lock.lock();
    try {
      doRegisterIfDue(integration, universe, integrations, errors, unreachable);
    } finally {
      lock.unlock();
    }
  }

  private void doRegisterIfDue(
      AeonIntegration integration,
      Universe universe,
      Map<UUID, AeonIntegration> integrations,
      Map<UUID, String> errors,
      Set<UUID> unreachable) {
    UUID universeUuid = universe.getUniverseUUID();
    AeonRegisteredUniverse registered = AeonRegisteredUniverse.get(universeUuid);
    if (registered != null && !registered.getIntegrationUuid().equals(integration.getUuid())) {
      // Still registered through the integration it used before; it moves once that is undone.
      // Said here as well, or this integration would look fine while YBM does not have the
      // universe through it.
      AeonIntegration previous = integrations.get(registered.getIntegrationUuid());
      errors.putIfAbsent(
          integration.getUuid(),
          "Universe "
              + universe.getName()
              + " is waiting to be deregistered from Aeon integration "
              + (previous == null
                  ? registered.getIntegrationUuid()
                  : "'" + previous.getName() + "'")
              + " before it can register through this one");
      return;
    }
    Instant now = clock.instant();
    TaskState tasks = taskState(universeUuid);
    Pushed last = pushed.get(universeUuid);
    if (registered != null
        && last != null
        && last.integrationUuid().equals(integration.getUuid())
        && last.version() == universe.getVersion()
        && Objects.equals(last.tasks(), tasks)
        && last.at().plus(HEARTBEAT).isAfter(now)) {
      // Not pushed again yet, so YBM's last answer still stands.
      reportPerfAdvisorError(integration, universe, last.perfAdvisorError(), errors);
      return;
    }
    PerfAdvisorStatus status;
    try {
      status = push(integration, universe);
    } catch (Exception e) {
      if (isUnreachable(e)) {
        unreachable.add(integration.getUuid());
      }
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
    String perfAdvisorError = perfAdvisorError(status);
    recordPush(integration, universe, registered, tasks, now, perfAdvisorError);
    reportPerfAdvisorError(integration, universe, perfAdvisorError, errors);
  }

  private PerfAdvisorStatus push(AeonIntegration integration, Universe universe) {
    return ybm.register(
        integration.getYbmUrl(),
        integration.getServiceKey(),
        AeonIntegrationService.claims(integration),
        universe.getUniverseUUID(),
        export.registration(universe));
  }

  private void recordPush(
      AeonIntegration integration,
      Universe universe,
      AeonRegisteredUniverse registered,
      TaskState tasks,
      Instant now,
      String perfAdvisorError) {
    UUID universeUuid = universe.getUniverseUUID();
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
    pushed.put(
        universeUuid,
        new Pushed(integration.getUuid(), universe.getVersion(), tasks, now, perfAdvisorError));
  }

  /**
   * Why YBM's Perf Advisor could not take the universe, from YBM's answer to a push: its own
   * reason, or a generic one when the universe asks for it but is not registered there. Null when
   * it is fine, or when YBM did not say.
   */
  private static String perfAdvisorError(PerfAdvisorStatus status) {
    if (status == null) {
      return null;
    }
    if (status.error() != null) {
      return status.error();
    }
    if (status.wanted() && !status.registered()) {
      return "it is not registered with YugabyteDB Aeon's Perf Advisor";
    }
    return null;
  }

  private static void reportPerfAdvisorError(
      AeonIntegration integration,
      Universe universe,
      String perfAdvisorError,
      Map<UUID, String> errors) {
    if (perfAdvisorError != null) {
      errors.putIfAbsent(
          integration.getUuid(),
          "YugabyteDB Aeon's Perf Advisor cannot take universe "
              + universe.getName()
              + ": "
              + perfAdvisorError);
    }
  }

  private static TaskState taskState(UUID universeUuid) {
    return TaskState.of(AeonUniverseExport.recentTasks(universeUuid));
  }
}
