package com.yugabyte.yw.commissioner.tasks.subtasks;

import com.yugabyte.yw.commissioner.BaseTaskDependencies;
import com.yugabyte.yw.commissioner.tasks.UniverseTaskBase;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams;
import com.yugabyte.yw.forms.VMImageUpgradeParams.ImageBundleUpgradeInfo;
import com.yugabyte.yw.models.ImageBundle;
import com.yugabyte.yw.models.Universe;
import com.yugabyte.yw.models.Universe.UniverseUpdater;
import java.util.List;
import java.util.UUID;
import javax.inject.Inject;
import lombok.extern.slf4j.Slf4j;

@Slf4j
public class UpdateClusterUserIntent extends UniverseTaskBase {

  @Inject
  protected UpdateClusterUserIntent(BaseTaskDependencies baseTaskDependencies) {
    super(baseTaskDependencies);
  }

  public static class Params extends UniverseDefinitionTaskParams {
    public List<ImageBundleUpgradeInfo> imageBundles;
  }

  protected Params taskParams() {
    return (Params) taskParams;
  }

  @Override
  public String getName() {
    return super.getName() + "(" + taskParams().getUniverseUUID() + ")";
  }

  @Override
  public void run() {
    try {
      log.info("Running {}", getName());
      // Create the update lambda.
      UniverseUpdater updater =
          new UniverseUpdater() {
            @Override
            public void run(Universe universe) {
              // If this universe is not being edited, fail the request.
              UniverseDefinitionTaskParams universeDetails = universe.getUniverseDetails();
              if (!universeDetails.updateInProgress) {
                String errMsg =
                    "UserUniverse " + taskParams().getUniverseUUID() + " is not being edited.";
                log.error(errMsg);
                throw new RuntimeException(errMsg);
              }

              for (ImageBundleUpgradeInfo info : taskParams().imageBundles) {
                UniverseDefinitionTaskParams.Cluster cluster =
                    universeDetails.getClusterByUuid(info.getClusterUuid());
                if (cluster == null) {
                  // Should not happen since we fill the taskParams().imageBundles based on
                  // cluster ids.
                  throw new IllegalStateException(
                      "Cluster " + info.getClusterUuid() + " not found");
                }
                UUID providerUUID =
                    ImageBundle.getOrBadRequest(info.getImageBundleUuid()).getProvider().getUuid();
                if (!cluster.userIntent.getAllProviderUUIDs().contains(providerUUID)) {
                  // Should not happen since we validate that in VMImageUpgradeParams.
                  throw new IllegalStateException(
                      "Provider " + providerUUID + " is not in cluster " + cluster.uuid);
                }
                cluster.userIntent.setProviderImageBundleUUID(
                    providerUUID, info.getImageBundleUuid());
              }
              universe.setUniverseDetails(universeDetails);
            }
          };
      // Perform the update. If unsuccessful, this will throw a runtime exception which we do not
      // catch as we want to fail.
      saveUniverseDetails(updater);
    } catch (Exception e) {
      String msg = getName() + " failed with exception " + e.getMessage();
      log.warn(msg, e.getMessage());
      throw new RuntimeException(msg, e);
    }
  }
}
