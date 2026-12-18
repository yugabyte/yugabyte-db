// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.commissioner.tasks.subtasks;

import com.google.inject.Inject;
import com.yugabyte.yw.cloud.CloudAPI;
import com.yugabyte.yw.cloud.azu.AZUClientFactory;
import com.yugabyte.yw.cloud.azu.AZUResourceGroupApiClient;
import com.yugabyte.yw.cloud.gcp.GCPProjectApiClient;
import com.yugabyte.yw.cloud.gcp.GCPProjectApiClientFactory;
import com.yugabyte.yw.commissioner.BaseTaskDependencies;
import com.yugabyte.yw.commissioner.Common;
import com.yugabyte.yw.commissioner.tasks.params.ServerSubTaskParams;
import com.yugabyte.yw.common.utils.CapacityReservationUtil;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams;
import com.yugabyte.yw.metrics.CapacityReservationMetrics;
import com.yugabyte.yw.models.Provider;
import com.yugabyte.yw.models.Region;
import com.yugabyte.yw.models.Universe;
import java.util.ArrayList;
import java.util.Collections;
import java.util.List;
import java.util.Set;
import java.util.UUID;
import java.util.stream.Collectors;
import lombok.extern.slf4j.Slf4j;
import play.libs.Json;

@Slf4j
public class DeleteCapacityReservation extends ServerSubTaskBase {
  private AZUClientFactory azuClientFactory;
  private CloudAPI.Factory cloudAPIFactory;
  private GCPProjectApiClientFactory gcpClientFactory;
  private CapacityReservationMetrics reservationMetrics;

  @Inject
  protected DeleteCapacityReservation(
      BaseTaskDependencies baseTaskDependencies,
      AZUClientFactory azuClientFactory,
      CloudAPI.Factory cloudAPIFactory,
      GCPProjectApiClientFactory gcpClientFactory,
      CapacityReservationMetrics reservationMetrics) {
    super(baseTaskDependencies);
    this.azuClientFactory = azuClientFactory;
    this.cloudAPIFactory = cloudAPIFactory;
    this.gcpClientFactory = gcpClientFactory;
    this.reservationMetrics = reservationMetrics;
  }

  public static class Params extends ServerSubTaskParams {
    // If true, GCP reservations are deleted only when inUseCount == count.
    // Set to false on error-path cleanup to force-delete orphaned reservations.
    public boolean deleteOnlyIfFullyUtilized = true;
    // Set on force delete of the universe.
    public boolean ignoreErrors;
  }

  @Override
  protected DeleteCapacityReservation.Params taskParams() {
    return (DeleteCapacityReservation.Params) taskParams;
  }

  @Override
  public void run() {
    try {
      deleteReservations();
    } catch (RuntimeException e) {
      if (!taskParams().ignoreErrors) {
        throw e;
      }
      log.warn("Ignoring error deleting capacity reservations", e);
    }
  }

  private void deleteReservations() {
    Universe universe = Universe.getOrBadRequest(taskParams().getUniverseUUID());
    UniverseDefinitionTaskParams.CapacityReservationState capacityReservationState =
        universe.getUniverseDetails().getCapacityReservationState();
    if (capacityReservationState == null) {
      log.debug("No capacity reservation recorded");
      deleteUntrackedOciReservations(universe);
      return;
    }
    Set<UUID> providers =
        universe.getUniverseDetails().clusters.stream()
            .flatMap(c -> c.userIntent.getAllProviderUUIDs().stream())
            .collect(Collectors.toSet());
    boolean succeeded = false;
    try {
      for (UUID providerUUID : providers) {
        Provider provider = Provider.getOrBadRequest(providerUUID);
        UniverseDefinitionTaskParams.ReservationInfo reservationForProviderType =
            CapacityReservationUtil.getReservationForProvider(capacityReservationState, provider);
        if (reservationForProviderType == null) {
          log.debug("No reservation for cloud {}", provider.getCloudCode());
          continue;
        }
        log.debug("Got reservation {} from db", Json.toJson(reservationForProviderType));
        if (reservationForProviderType
            instanceof UniverseDefinitionTaskParams.AzureReservationInfo azureReservationInfo) {
          AZUResourceGroupApiClient apiClient = azuClientFactory.getClient(provider);
          Set<String> groups = apiClient.listCapacityReservationGroups();
          for (UniverseDefinitionTaskParams.AzureRegionReservation regionReservation :
              new ArrayList<>(azureReservationInfo.getReservationsByRegionMap().values())) {
            if (groups.contains(regionReservation.getGroupName())) {
              Set<String> reservations =
                  apiClient.listCapacityReservations(regionReservation.getGroupName());
              regionReservation
                  .getReservationsByType()
                  .forEach(
                      (instanceType, perInstanceType) -> {
                        perInstanceType
                            .getZonedReservation()
                            .forEach(
                                (zoneId, reservation) -> {
                                  if (reservations.remove(reservation.getReservationName())) {
                                    log.debug(
                                        "Deleting reservation {} with {} vms",
                                        reservation.getReservationName(),
                                        reservation.getVmNames());
                                    reservationMetrics.wrapWithMetrics(
                                        universe.getUniverseUUID(),
                                        reservation.getVmNames().size(),
                                        Common.CloudType.azu,
                                        CapacityReservationUtil.ReservationAction.RELEASE,
                                        () -> {
                                          apiClient.deleteCapacityReservation(
                                              regionReservation.getGroupName(),
                                              reservation.getReservationName(),
                                              reservation.getVmNames());
                                          return null;
                                        });
                                  } else {
                                    log.debug(
                                        "Reservation {} is not found",
                                        reservation.getReservationName());
                                  }
                                });
                      });
              // This should not happen but just for the sake of safety.
              reservations.forEach(
                  r ->
                      apiClient.deleteCapacityReservation(
                          regionReservation.getGroupName(), r, Collections.emptySet()));
              log.debug("Deleting region reservation {}", regionReservation.getGroupName());
              reservationMetrics.wrapWithMetrics(
                  universe.getUniverseUUID(),
                  1,
                  Common.CloudType.azu,
                  CapacityReservationUtil.ReservationAction.DELETE_GROUP,
                  () -> {
                    apiClient.deleteCapacityReservationGroup(regionReservation.getGroupName());
                    return null;
                  });
            } else {
              log.debug("Group not found: {}", regionReservation.getGroupName());
            }
            azureReservationInfo.getReservationsByRegionMap().remove(regionReservation.getRegion());
          }
          capacityReservationState.getAzureReservationInfos().remove(providerUUID);
        } else if (reservationForProviderType
            instanceof UniverseDefinitionTaskParams.AwsReservationInfo awsReservationInfo) {
          CloudAPI cloudAPI = cloudAPIFactory.get(provider.getCloudCode().name());
          for (UniverseDefinitionTaskParams.AwsZoneReservation zoneReservation :
              new ArrayList<>(awsReservationInfo.getReservationsByZoneMap().values())) {
            zoneReservation
                .getReservationsByType()
                .forEach(
                    (instanceType, perInstanceType) -> {
                      perInstanceType
                          .getZonedReservation()
                          .forEach(
                              (zoneId, reservation) -> {
                                if (reservation.getReservationName() != null) {
                                  log.debug(
                                      "Deleting reservation {} with {} vms",
                                      reservation.getReservationName(),
                                      reservation.getVmNames());
                                  reservationMetrics.wrapWithMetrics(
                                      universe.getUniverseUUID(),
                                      reservation.getVmNames().size(),
                                      Common.CloudType.aws,
                                      CapacityReservationUtil.ReservationAction.RELEASE,
                                      () -> {
                                        cloudAPI.deleteCapacityReservation(
                                            provider,
                                            zoneReservation.getRegion(),
                                            reservation.getReservationName());
                                        return null;
                                      });
                                }
                              });
                    });
            awsReservationInfo.getReservationsByZoneMap().remove(zoneReservation.getZone());
          }
          capacityReservationState.getAwsReservationInfos().remove(providerUUID);
        } else if (reservationForProviderType
            instanceof UniverseDefinitionTaskParams.GcpReservationInfo gcpReservationInfo) {
          GCPProjectApiClient apiClient = gcpClientFactory.getClient(provider);
          for (UniverseDefinitionTaskParams.GcpZoneReservation zoneReservation :
              new ArrayList<>(gcpReservationInfo.getReservationsByZoneMap().values())) {
            zoneReservation
                .getReservationsByType()
                .forEach(
                    (instanceType, perInstanceType) -> {
                      perInstanceType
                          .getZonedReservation()
                          .forEach(
                              (zoneId, reservation) -> {
                                if (reservation.getReservationName() != null) {
                                  try {
                                    apiClient.deleteCapacityReservation(
                                        reservation.getReservationName(),
                                        zoneReservation.getZone(),
                                        taskParams().deleteOnlyIfFullyUtilized);
                                  } catch (java.io.IOException e) {
                                    log.error(
                                        "Failed to delete capacity reservation: "
                                            + zoneReservation.getReservationName()
                                            + " in zone: "
                                            + zoneReservation.getZone(),
                                        e);
                                  }
                                }
                              });
                    });
            gcpReservationInfo.getReservationsByZoneMap().remove(zoneReservation.getZone());
          }
          capacityReservationState.getGcpReservationInfos().remove(providerUUID);
        } else if (reservationForProviderType
            instanceof UniverseDefinitionTaskParams.OciReservationInfo ociReservationInfo) {
          CloudAPI cloudAPI = cloudAPIFactory.get(provider.getCloudCode().name());
          for (UniverseDefinitionTaskParams.OciZoneReservation zoneReservation :
              new ArrayList<>(ociReservationInfo.getReservationsByZoneMap().values())) {
            zoneReservation
                .getReservationsByType()
                .forEach(
                    (instanceType, perInstanceType) ->
                        perInstanceType
                            .getZonedReservation()
                            .forEach(
                                (zoneId, reservation) -> {
                                  if (reservation.getReservationName() == null) {
                                    return;
                                  }
                                  log.debug(
                                      "Deleting reservation {} with {} vms",
                                      reservation.getReservationName(),
                                      reservation.getVmNames());
                                  reservationMetrics.wrapWithMetrics(
                                      universe.getUniverseUUID(),
                                      reservation.getVmNames().size(),
                                      Common.CloudType.oci,
                                      CapacityReservationUtil.ReservationAction.RELEASE,
                                      () -> {
                                        cloudAPI.deleteCapacityReservation(
                                            provider,
                                            zoneReservation.getRegion(),
                                            reservation.getReservationName());
                                        return null;
                                      });
                                }));
            ociReservationInfo.getReservationsByZoneMap().remove(zoneReservation.getZone());
          }
          capacityReservationState.getOciReservationInfos().remove(providerUUID);
        }
      }
      deleteUntrackedOciReservations(universe);
      succeeded = true;
    } finally {
      getTaskCache().delete(CapacityReservationUtil.CAPACITY_RESERVATION_KEY);
      UniverseDefinitionTaskParams.CapacityReservationState toSave =
          succeeded ? null : capacityReservationState;
      Universe.saveDetails(
          taskParams().getUniverseUUID(),
          u -> u.getUniverseDetails().setCapacityReservationState(toSave));
    }
  }

  // An OCI reservation ID is recorded only after the reservation becomes Active, so one created
  // before a YBA restart is found only by its universe-uuid tag. OCI reservations never expire.
  private void deleteUntrackedOciReservations(Universe universe) {
    for (Provider provider :
        CapacityReservationUtil.getOciProvidersWithReservationEnabled(confGetter, universe)) {
      CloudAPI cloudAPI = cloudAPIFactory.get(provider.getCloudCode().name());
      for (Region region : provider.getRegions()) {
        List<String> deleted =
            cloudAPI.deleteUniverseCapacityReservations(
                provider, region.getCode(), universe.getUniverseUUID());
        if (!deleted.isEmpty()) {
          log.info(
              "Deleted untracked capacity reservations {} in region {}", deleted, region.getCode());
        }
      }
    }
  }
}
