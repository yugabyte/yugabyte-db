// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.commissioner;

import com.google.api.services.compute.model.Reservation;
import com.google.common.annotations.VisibleForTesting;
import com.google.inject.Inject;
import com.google.inject.Singleton;
import com.yugabyte.yw.cloud.gcp.GCPProjectApiClient;
import com.yugabyte.yw.cloud.gcp.GCPProjectApiClientFactory;
import com.yugabyte.yw.common.PlatformScheduler;
import com.yugabyte.yw.common.config.GlobalConfKeys;
import com.yugabyte.yw.common.config.RuntimeConfGetter;
import com.yugabyte.yw.models.Provider;
import java.io.IOException;
import java.time.Clock;
import java.time.Duration;
import java.time.Instant;
import java.util.HashSet;
import java.util.List;
import java.util.Map;
import java.util.Set;
import java.util.concurrent.ConcurrentHashMap;
import lombok.extern.slf4j.Slf4j;

/**
 * Background garbage collector that periodically scans all GCP capacity reservations across all
 * zones in the GCP project and, among those created by YBA, deletes:
 *
 * <ul>
 *   <li>Reservations that this GC has seen fully utilized ({@code inUseCount == count}) for a
 *       configured time (default 1 hour). GCP counts a VM that is still launching as using the
 *       reservation, and deleting the reservation then can fail the launch. The creation time can't
 *       tell this, because a rolling operation may launch its last VM hours after reserving.
 *   <li>Empty reservations ({@code inUseCount == 0}) older than a configured age (default 1 hour),
 *       which are treated as orphaned leftovers from abandoned or partially cleaned-up operations.
 * </ul>
 *
 * <p>Tasks don't delete the GCP reservations they create, so this GC and the TTL set on each
 * reservation are the only cleanup.
 *
 * <p>Reservations not created by YBA are never deleted, whatever their utilization or age.
 *
 * <p>Partially utilized reservations are left alone so shared capacity used by other universes is
 * not released early.
 *
 * <p>YBA uses a single GCP project across all providers, so this GC picks any available GCP
 * provider for credentials and scans the project once per cycle.
 *
 * <p>This runs as a singleton scheduled task using {@link PlatformScheduler}.
 */
@Singleton
@Slf4j
public class GcpCapacityReservationGC {

  private final PlatformScheduler platformScheduler;
  private final RuntimeConfGetter confGetter;
  private final GCPProjectApiClientFactory gcpClientFactory;
  private final Clock clock;

  // When this GC first saw each reservation full, by "zone/name". Kept only in memory: a restart
  // delays the deletion, it never makes it earlier.
  private final Map<String, Instant> firstSeenFull = new ConcurrentHashMap<>();

  @Inject
  public GcpCapacityReservationGC(
      PlatformScheduler platformScheduler,
      RuntimeConfGetter confGetter,
      GCPProjectApiClientFactory gcpClientFactory) {
    this(platformScheduler, confGetter, gcpClientFactory, Clock.systemUTC());
  }

  @VisibleForTesting
  GcpCapacityReservationGC(
      PlatformScheduler platformScheduler,
      RuntimeConfGetter confGetter,
      GCPProjectApiClientFactory gcpClientFactory,
      Clock clock) {
    this.platformScheduler = platformScheduler;
    this.confGetter = confGetter;
    this.gcpClientFactory = gcpClientFactory;
    this.clock = clock;
  }

  /** Starts the periodic garbage collection schedule. */
  public void start() {
    Duration gcInterval = confGetter.getGlobalConf(GlobalConfKeys.gcpCapacityReservationGcInterval);
    platformScheduler.schedule(
        getClass().getSimpleName(), Duration.ZERO, gcInterval, this::scheduleRunner);
  }

  /**
   * Main GC loop. Finds any GCP provider for credentials, lists all reservations across zones in
   * the project, and deletes the YBA-created ones that have been full or empty for long enough.
   */
  void scheduleRunner() {
    if (!confGetter.getGlobalConf(GlobalConfKeys.gcpCapacityReservationGcEnabled)) {
      log.debug("GCP capacity reservation GC is disabled, skipping run");
      firstSeenFull.clear();
      return;
    }
    log.info("Running GCP Capacity Reservation Garbage Collector");
    try {
      Provider provider =
          Provider.getAll().stream()
              .filter(p -> p.getCloudCode() == Common.CloudType.gcp)
              .findFirst()
              .orElse(null);

      if (provider == null) {
        log.debug("No GCP provider found, skipping capacity reservation GC");
        return;
      }

      cleanupReservations(provider);
    } catch (Exception e) {
      log.error("Error running GCP capacity reservation garbage collector", e);
    }
  }

  /**
   * Lists all reservations in the GCP project and, among those created by YBA, deletes those seen
   * fully utilized for the configured time, plus empty ones older than the configured age.
   *
   * @param provider a GCP provider used for project credentials
   */
  private void cleanupReservations(Provider provider) {
    GCPProjectApiClient apiClient = gcpClientFactory.getClient(provider);
    Duration emptyAge = confGetter.getGlobalConf(GlobalConfKeys.gcpCapacityReservationGcEmptyAge);
    Duration fullAge = confGetter.getGlobalConf(GlobalConfKeys.gcpCapacityReservationGcFullAge);

    Map<String, List<Reservation>> reservationsByZone;
    try {
      reservationsByZone = apiClient.listAllCapacityReservations();
    } catch (IOException e) {
      log.error("Failed to list GCP capacity reservations", e);
      return;
    }

    Instant now = clock.instant();
    updateFirstSeenFull(reservationsByZone, now);

    if (reservationsByZone.isEmpty()) {
      log.debug("No capacity reservations found in GCP project");
      return;
    }

    int totalReservations = 0;
    int notYbaCount = 0;
    int deletedCount = 0;
    int failedCount = 0;

    for (Map.Entry<String, List<Reservation>> entry : reservationsByZone.entrySet()) {
      String zone = entry.getKey();
      List<Reservation> reservations = entry.getValue();

      for (Reservation reservation : reservations) {
        totalReservations++;
        String reservationName = reservation.getName();

        if (!GCPProjectApiClient.isReservationCreatedByYba(reservation)) {
          notYbaCount++;
          log.debug(
              "Reservation {} in zone {} was not created by YBA, skipping", reservationName, zone);
          continue;
        }

        Instant fullSince = firstSeenFull.get(fullKey(zone, reservation));
        boolean fullLongEnough = fullSince != null && !fullSince.plus(fullAge).isAfter(now);
        boolean emptyAndOld =
            GCPProjectApiClient.isReservationEmpty(reservation)
                && GCPProjectApiClient.isReservationOlderThan(reservation, emptyAge);

        if (!fullLongEnough && !emptyAndOld) {
          log.debug(
              "Reservation {} in zone {} is partially utilized, or not full or empty for long"
                  + " enough, skipping",
              reservationName,
              zone);
          continue;
        }

        try {
          boolean deleted;
          if (fullLongEnough) {
            log.info(
                "Reservation {} in zone {} has been fully utilized since at least {}, deleting",
                reservationName,
                zone,
                fullSince);
            deleted =
                apiClient.deleteCapacityReservation(
                    reservationName, zone, true /* deleteOnlyIfFullyUtilized */);
          } else {
            log.info(
                "Reservation {} in zone {} is empty and older than {}, deleting",
                reservationName,
                zone,
                emptyAge);
            deleted = apiClient.deleteCapacityReservationIfEmpty(reservationName, zone);
          }

          if (deleted) {
            deletedCount++;
            log.info("Successfully deleted reservation {} in zone {}", reservationName, zone);
          } else {
            // Reservation state may have changed between list and delete; this is not an error.
            log.info(
                "Reservation {} in zone {} was not deleted (state may have changed)",
                reservationName,
                zone);
          }
        } catch (IOException e) {
          failedCount++;
          log.error("Failed to delete reservation {} in zone {}", reservationName, zone, e);
        }
      }
    }

    log.info(
        "GCP capacity reservation GC complete: total={}, notCreatedByYba={}, deleted={}, failed={}",
        totalReservations,
        notYbaCount,
        deletedCount,
        failedCount);
  }

  /** Records reservations that became full and forgets those that are gone or no longer full. */
  private void updateFirstSeenFull(Map<String, List<Reservation>> reservationsByZone, Instant now) {
    Set<String> fullNow = new HashSet<>();
    reservationsByZone.forEach(
        (zone, reservations) ->
            reservations.stream()
                .filter(GCPProjectApiClient::isReservationCreatedByYba)
                .filter(GCPProjectApiClient::isReservationFullyUtilized)
                .forEach(r -> fullNow.add(fullKey(zone, r))));
    firstSeenFull.keySet().retainAll(fullNow);
    fullNow.forEach(key -> firstSeenFull.putIfAbsent(key, now));
  }

  private static String fullKey(String zone, Reservation reservation) {
    return zone + "/" + reservation.getName();
  }
}
