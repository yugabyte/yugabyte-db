// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.forms;

import static play.mvc.Http.Status.BAD_REQUEST;

import com.fasterxml.jackson.annotation.JsonIgnoreProperties;
import com.fasterxml.jackson.databind.annotation.JsonDeserialize;
import com.google.common.annotations.VisibleForTesting;
import com.yugabyte.yw.common.PlatformServiceException;
import com.yugabyte.yw.common.Util;
import com.yugabyte.yw.common.certmgmt.RpcClientCert;
import com.yugabyte.yw.common.gflags.GFlagsUtil;
import com.yugabyte.yw.models.Universe;
import com.yugabyte.yw.models.XClusterConfig;

/**
 * Turns on useNodeToNodeClientCerts for an existing universe. Non-rolling only: one DB gflag both
 * sends and requires the client cert, so during a roll a restarted server would refuse the peers
 * that haven't restarted yet.
 */
@JsonIgnoreProperties(ignoreUnknown = true)
@JsonDeserialize(converter = EnableNodeToNodeClientCertsParams.Converter.class)
public class EnableNodeToNodeClientCertsParams extends UpgradeTaskParams {

  // The first YBC that presents client certs and accepts require_client_certificates
  // (PLAT-23360). RpcClientCert's DB version floor covers YBC bundled in the DB image only.
  @VisibleForTesting static final String MIN_YBC_VERSION = "2.2.0.4-b13";

  public EnableNodeToNodeClientCertsParams() {
    upgradeOption = UpgradeOption.NON_ROLLING_UPGRADE;
  }

  @Override
  public boolean isKubernetesUpgradeSupported() {
    return true;
  }

  @Override
  public void verifyParams(Universe universe, boolean isFirstTry) {
    super.verifyParams(universe, isFirstTry);
    if (upgradeOption != UpgradeOption.NON_ROLLING_UPGRADE) {
      throw new PlatformServiceException(
          BAD_REQUEST, "Client certificates can only be enabled with a non-rolling upgrade.");
    }
    // A retry runs after the setting was saved, so only the first try checks it.
    if (!isFirstTry) {
      return;
    }
    if (RpcClientCert.isClientCertRequired(universe)) {
      throw new PlatformServiceException(
          BAD_REQUEST, "Universe " + universe.getName() + " already uses client certificates.");
    }
    validateEligible(universe);
  }

  /** Rejects a universe that can't have client certificates turned on in its current state. */
  public static void validateEligible(Universe universe) {
    UniverseDefinitionTaskParams details = universe.getUniverseDetails();
    // A rollback could go below the version floor that validateSupported checks.
    if (details.softwareUpgradeState != SoftwareUpgradeState.Ready) {
      throw new PlatformServiceException(
          BAD_REQUEST,
          String.format(
              "Cannot enable client certificates in software upgrade state %s. Finalize or roll"
                  + " back the software upgrade first.",
              details.softwareUpgradeState));
    }
    RpcClientCert.validateSupported(details);
    for (Cluster cluster : details.clusters) {
      GFlagsUtil.validateNodeToNodeClientCerts(cluster.userIntent, true);
    }
    UserIntent intent = details.getPrimaryCluster().userIntent;
    if (universe.isYbcEnabled()
        && !intent.isUseYbdbInbuiltYbc()
        && (details.getYbcSoftwareVersion() == null
            || Util.compareYbVersions(details.getYbcSoftwareVersion(), MIN_YBC_VERSION, true)
                < 0)) {
      throw new PlatformServiceException(
          BAD_REQUEST,
          String.format(
              "Client certificates require YBC %s or later; the universe has YBC %s. Upgrade YBC"
                  + " first.",
              MIN_YBC_VERSION, details.getYbcSoftwareVersion()));
    }
    // Once this universe requires client certs, a peer universe's xCluster client must present
    // one. It does only if that universe has node_to_node_encryption_use_client_certificates on
    // too (and runs a DB with DB-25146: 2026.1.4.0-b81 or 2.33.0.0-b84), and YBA doesn't
    // coordinate that across universes.
    if (!XClusterConfig.getByUniverseUuid(universe.getUniverseUUID()).isEmpty()) {
      throw new PlatformServiceException(
          BAD_REQUEST,
          "Client certificates can't be enabled on a universe in an xCluster or DR config.");
    }
  }

  public static class Converter extends BaseConverter<EnableNodeToNodeClientCertsParams> {}
}
