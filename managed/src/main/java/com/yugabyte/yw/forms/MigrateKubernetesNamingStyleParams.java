// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.forms;

import static play.mvc.Http.Status.BAD_REQUEST;
import static play.mvc.Http.Status.CONFLICT;

import com.fasterxml.jackson.annotation.JsonIgnoreProperties;
import com.fasterxml.jackson.databind.annotation.JsonDeserialize;
import com.yugabyte.yw.common.KubernetesUtil;
import com.yugabyte.yw.common.PlatformServiceException;
import com.yugabyte.yw.common.Util;
import com.yugabyte.yw.models.Universe;
import io.swagger.annotations.ApiModelProperty;
import javax.annotation.Nullable;

/** Moves a Kubernetes universe from the old Helm naming style to the new one. */
@JsonIgnoreProperties(ignoreUnknown = true)
@JsonDeserialize(converter = MigrateKubernetesNamingStyleParams.Converter.class)
public class MigrateKubernetesNamingStyleParams extends UpgradeTaskParams {

  @ApiModelProperty(
      value =
          "Tservers of each AZ moved in one step. 0 moves every tserver of an AZ at once. Default:"
              + " the yb.task.full_move.roll_batch_size runtime config",
      required = false)
  @Nullable
  public Integer batchSize;

  @Override
  public boolean isKubernetesUpgradeSupported() {
    return true;
  }

  @Override
  public void verifyParams(Universe universe, boolean isFirstTry) {
    super.verifyParams(universe, isFirstTry);
    UniverseDefinitionTaskParams details = universe.getUniverseDetails();
    if (!Util.isKubernetesBasedUniverse(universe)) {
      throw new PlatformServiceException(
          BAD_REQUEST, "Only a Kubernetes universe has a Helm naming style to migrate.");
    }
    if (!isFirstTry) {
      // A retry finishes what the first attempt started. The checks below were true then, and the
      // first attempt may have made some of them false since.
      return;
    }
    if (details.useNewHelmNamingStyle) {
      throw new PlatformServiceException(
          CONFLICT,
          String.format(
              "Universe %s already uses the new Helm naming style.", universe.getUniverseUUID()));
    }
    if (details.isKubernetesOperatorControlled) {
      throw new PlatformServiceException(
          BAD_REQUEST, "A universe managed by the Kubernetes operator can't be migrated.");
    }
    if (details.universePaused) {
      throw new PlatformServiceException(CONFLICT, "Resume the universe before migrating it.");
    }
    for (Cluster cluster : details.clusters) {
      String version = cluster.userIntent.ybSoftwareVersion;
      if (!KubernetesUtil.isNamingStyleMigrationSupported(version)) {
        throw new PlatformServiceException(
            CONFLICT,
            String.format(
                "The Helm naming style migration needs YugabyteDB %s or later (preview: %s), and"
                    + " the %s cluster runs %s. Upgrade the software first.",
                KubernetesUtil.MIN_VERSION_NAMING_STYLE_MIGRATION_STABLE,
                KubernetesUtil.MIN_VERSION_NAMING_STYLE_MIGRATION_PREVIEW,
                cluster.clusterType,
                version));
      }
    }
    if (batchSize != null && batchSize < 0) {
      throw new PlatformServiceException(BAD_REQUEST, "batchSize must be 0 or more.");
    }
  }

  public static class Converter extends BaseConverter<MigrateKubernetesNamingStyleParams> {}
}
