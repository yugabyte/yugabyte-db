// Copyright (c) YugabyteDB, Inc.
package com.yugabyte.yw.commissioner.tasks;

import com.fasterxml.jackson.annotation.JsonIgnore;
import com.yugabyte.yw.commissioner.BaseTaskDependencies;
import com.yugabyte.yw.commissioner.ITask.Abortable;
import com.yugabyte.yw.commissioner.ITask.Retryable;
import com.yugabyte.yw.forms.UniverseTaskParams;
import com.yugabyte.yw.models.PitrConfig;
import com.yugabyte.yw.models.Universe;
import com.yugabyte.yw.models.XClusterConfig;
import java.util.Optional;
import java.util.UUID;
import javax.inject.Inject;
import lombok.extern.slf4j.Slf4j;
import org.yb.client.DeleteSnapshotScheduleResponse;
import org.yb.client.ListSnapshotSchedulesResponse;
import org.yb.client.SnapshotScheduleInfo;
import org.yb.client.YBClientApi;

@Slf4j
@Retryable
@Abortable
public class DeletePitrConfig extends UniverseTaskBase {

  @Inject
  protected DeletePitrConfig(BaseTaskDependencies baseTaskDependencies) {
    super(baseTaskDependencies);
  }

  public static class Params extends UniverseTaskParams {
    // The universe UUID must be stored in universeUUID field.

    // The UUID of the PITR config to delete.
    public UUID pitrConfigUuid;

    public boolean ignoreErrors;

    // The xCluster config that deletes the PITR config in order to recreate it, if any. If the
    // PITR config was not created for DR, that and its name are recorded on this xCluster config
    // so that the PITR config that replaces it, possibly in a later attempt, is not owned by DR
    // either and has the same name.
    @JsonIgnore public XClusterConfig recreatingXClusterConfig;
  }

  @Override
  protected Params taskParams() {
    return (Params) taskParams;
  }

  @Override
  public String getName() {
    return String.format(
        "%s(Universe=%s,pitrConfigUuid=%s)",
        super.getName(), taskParams().getUniverseUUID(), taskParams().pitrConfigUuid);
  }

  @Override
  public void run() {
    Optional<PitrConfig> optionalPitrConfig = PitrConfig.maybeGet(taskParams().pitrConfigUuid);

    if (optionalPitrConfig.isPresent()) {
      PitrConfig pitrConfig = optionalPitrConfig.get();
      Universe universe = Universe.getOrBadRequest(taskParams().getUniverseUUID());
      try (YBClientApi client = ybService.getUniverseClient(universe)) {
        if (taskParams().recreatingXClusterConfig != null && !pitrConfig.isCreatedForDr()) {
          // Record it before the deletion: after it, nothing else says that the database had a
          // PITR config which was not created for DR, or what its name was.
          taskParams()
              .recreatingXClusterConfig
              .markPitrConfigExternallyOwned(
                  universe.getUniverseUUID(), pitrConfig.getDbName(), pitrConfig.getName());
        }
        ListSnapshotSchedulesResponse scheduleListResp = client.listSnapshotSchedules(null);
        for (SnapshotScheduleInfo scheduleInfo : scheduleListResp.getSnapshotScheduleInfoList()) {
          if (scheduleInfo.getSnapshotScheduleUUID().equals(pitrConfig.getUuid())) {
            DeleteSnapshotScheduleResponse resp =
                client.deleteSnapshotSchedule(pitrConfig.getUuid());
            if (resp.hasError()) {
              String errorMsg = "Failed due to error: " + resp.errorMessage();
              log.error(errorMsg);
              throw new RuntimeException(errorMsg);
            }
            log.debug("Successfully deleted pitr config with uuid {}", pitrConfig.getUuid());
            break;
          }
        }

        pitrConfig.delete();
      } catch (Exception e) {
        log.error("{} hit error : {}", getName(), e.getMessage());
        if (taskParams().ignoreErrors) {
          log.debug(
              "Ignoring error deleting pitrConfig with uuid: {} as ignoreErrors is set to true."
                  + " Error: {}",
              taskParams().pitrConfigUuid,
              e.getMessage());
          return;
        }
        throw new RuntimeException(e);
      }
    } else {
      log.info("The pitr config with uuid {} is already deleted", taskParams().pitrConfigUuid);
    }
  }
}
