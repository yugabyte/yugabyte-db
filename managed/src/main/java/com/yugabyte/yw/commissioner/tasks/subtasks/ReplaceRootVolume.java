// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.commissioner.tasks.subtasks;

import com.fasterxml.jackson.databind.JsonNode;
import com.yugabyte.yw.commissioner.BaseTaskDependencies;
import com.yugabyte.yw.commissioner.Common.CloudType;
import com.yugabyte.yw.commissioner.tasks.params.NodeTaskParams;
import com.yugabyte.yw.common.NodeManager;
import com.yugabyte.yw.common.Util;
import com.yugabyte.yw.common.utils.CapacityReservationUtil;
import com.yugabyte.yw.models.Provider;
import com.yugabyte.yw.models.Universe;
import com.yugabyte.yw.models.helpers.NodeDetails;
import java.util.Locale;
import java.util.Map;
import java.util.UUID;
import java.util.stream.Stream;
import javax.inject.Inject;
import lombok.extern.slf4j.Slf4j;
import org.apache.commons.lang3.StringUtils;

@Slf4j
public class ReplaceRootVolume extends NodeTaskBase {

  @Inject
  protected ReplaceRootVolume(BaseTaskDependencies baseTaskDependencies) {
    super(baseTaskDependencies);
  }

  public static class Params extends NodeTaskParams {
    // For OCI, the caller sets this to the target image ID, and OCI creates the new boot volume
    // from it during the replacement.
    public String replacementDisk;
    // AZ to node name to volume ID.
    public Map<UUID, Map<String, String>> bootDisksPerNodePerZone;
    public String rootDeviceName;
    public Map<UUID, String> rootDevicePerZone;
    public String capacityReservation;
    // The recorded root volume, which ybops attaches back if the swap fails on an instance that an
    // earlier swap left with no root volume or with the replacement. Not used on OCI.
    public String originalRootVolume;
    // OCI only: replace even a boot volume already created from the target image.
    public boolean forceReplacement;
  }

  @Override
  protected Params taskParams() {
    return (Params) taskParams;
  }

  @Override
  public void run() {
    UUID azUuid = taskParams().azUuid;
    if (azUuid == null) {
      throw new IllegalStateException("AZ must not be null");
    }
    Universe universe = getUniverse();
    NodeDetails nodeDetails = universe.getNode(taskParams().nodeName);
    Provider provider = Util.getProviderForNode(nodeDetails, universe);
    boolean isOci = provider.getCloudCode() == CloudType.oci;
    if (!isOci) {
      Map<String, String> bootDisksPerNode = taskParams().bootDisksPerNodePerZone.get(azUuid);
      if (bootDisksPerNode == null || bootDisksPerNode.isEmpty()) {
        throw new IllegalStateException("No available boot disks in AZ " + azUuid.toString());
      }
      taskParams().replacementDisk = bootDisksPerNode.get(taskParams().nodeName);
      taskParams().originalRootVolume = nodeDetails.cloudInfo.root_volume;
    }
    if (StringUtils.isBlank(taskParams().replacementDisk)) {
      throw new IllegalStateException(
          "No replacement boot disk or image for node " + taskParams().nodeName);
    }
    taskParams().capacityReservation =
        CapacityReservationUtil.getReservationIfPresent(
            getTaskCache(), provider, taskParams().nodeName);
    // Before anything changes, so a failure here leaves the node as it was. OCI doesn't report the
    // boot volume yet.
    if (!isOci) {
      recordPreviousRootVolume(nodeDetails);
    }
    // Delete node agent record as the image is going to be replaced.
    deleteNodeAgent(nodeDetails);
    if (taskParams().rootDevicePerZone != null) {
      String rootDeviceName = taskParams().rootDevicePerZone.get(azUuid);
      taskParams().rootDeviceName = rootDeviceName;
    }
    getNodeManager()
        .nodeCommand(NodeManager.NodeCommandType.Replace_Root_Volume, taskParams())
        .processErrors();

    // On OCI, replacementDisk is an image, and ybops does not report the new boot volume's ID.
    if (!isOci) {
      saveUniverseDetails(
          u -> {
            NodeDetails node = u.getNode(taskParams().nodeName);
            node.cloudInfo.root_volume = taskParams().replacementDisk;
          });
    }
  }

  /**
   * Records the root volume to go back to if the upgrade is rolled back. Only the first swap of a
   * node does: on a retry or rerun, the current root may already be a replacement.
   */
  private void recordPreviousRootVolume(NodeDetails nodeDetails) {
    if (StringUtils.isNotBlank(nodeDetails.cloudInfo.previous_root_volume)) {
      return;
    }
    // The cloud's answer comes first, as the root volume may have been changed outside YBA. An
    // instance that an earlier failed swap left with no root volume reports none.
    String attachedVolume =
        maybeGetInstancesDetails(taskParams(), true /* ensureSingleInstance */)
            .map(details -> details.get(0).get("root_volume"))
            .filter(volume -> !volume.isNull())
            .map(JsonNode::asText)
            .orElse(null);
    // The swap may already be done with nothing recorded, on a retry of an upgrade that an older
    // YBA started. The replacement is never the volume to go back to.
    String rootVolume =
        Stream.of(attachedVolume, nodeDetails.cloudInfo.root_volume)
            .filter(StringUtils::isNotBlank)
            .filter(volume -> !isSameDisk(volume, taskParams().replacementDisk))
            .findFirst()
            .orElse(null);
    if (rootVolume == null) {
      log.warn("The current root volume of node {} is unknown", nodeDetails.nodeName);
      return;
    }
    log.info("Root volume of node {} before the swap is {}", nodeDetails.nodeName, rootVolume);
    saveUniverseDetails(
        u -> u.getNode(taskParams().nodeName).cloudInfo.previous_root_volume = rootVolume);
  }

  /**
   * GCP disk URLs come both full and as a path from "projects/". Azure can return a resource
   * group's name in a different case.
   */
  private static boolean isSameDisk(String volume, String otherVolume) {
    return getDiskPath(volume).equals(getDiskPath(otherVolume));
  }

  private static String getDiskPath(String volume) {
    String path = volume.toLowerCase(Locale.ROOT);
    int index = path.indexOf("projects/");
    return index < 0 ? path : path.substring(index);
  }
}
