// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.commissioner.tasks.subtasks.check;

import static play.mvc.Http.Status.BAD_REQUEST;

import com.google.inject.Inject;
import com.yugabyte.yw.commissioner.BaseTaskDependencies;
import com.yugabyte.yw.commissioner.tasks.subtasks.ValidateGFlags;
import com.yugabyte.yw.common.PlatformServiceException;
import com.yugabyte.yw.common.Util;
import com.yugabyte.yw.common.config.GlobalConfKeys;
import com.yugabyte.yw.common.gflags.GFlagDetails;
import com.yugabyte.yw.common.services.YBClientService;
import com.yugabyte.yw.models.Universe;
import com.yugabyte.yw.models.helpers.NodeDetails;
import com.yugabyte.yw.models.helpers.NodeDetails.NodeState;
import java.util.Comparator;
import java.util.Map;
import lombok.extern.slf4j.Slf4j;

/**
 * Checks that the DB version an upgrade moves to accepts the universe's gflags. The flags can be
 * valid today and still stop the upgraded servers from starting: a default changed and now
 * conflicts with them, or they were staged with undefok for the new version. Only the new version's
 * own binaries know its defaults and the rules between flags, so this runs them.
 *
 * <p>The binaries only parse the flags, so one node checks the flags of every cluster and AZ.
 */
@Slf4j
public class ValidateGFlagsOnTargetVersion extends ValidateGFlags {

  // On a pod the release goes on the running DB's data disk, which must not fill up. It takes about
  // 2.5 GB, packed and unpacked.
  private static final long MIN_POD_FREE_SPACE_MB = 5 * 1024;

  private final TemporarySoftwareInstaller temporarySoftwareInstaller;

  private NodeDetails validatorNode;
  private String installDir;

  @Inject
  protected ValidateGFlagsOnTargetVersion(
      BaseTaskDependencies baseTaskDependencies,
      YBClientService ybClientService,
      TemporarySoftwareInstaller temporarySoftwareInstaller) {
    super(baseTaskDependencies, ybClientService);
    this.temporarySoftwareInstaller = temporarySoftwareInstaller;
  }

  @Override
  public void run() {
    Universe universe = Universe.getOrBadRequest(taskParams().getUniverseUUID());
    validatorNode = pickValidatorNode(universe);
    try {
      temporarySoftwareInstaller.runWithSoftware(
          universe,
          validatorNode,
          taskParams().ybSoftwareVersion,
          MIN_POD_FREE_SPACE_MB,
          dir -> {
            installDir = dir;
            super.run();
          });
    } catch (RuntimeException e) {
      if (installDir != null || !Util.isKubernetesBasedUniverse(universe)) {
        throw e;
      }
      // Unlike on VMs, the upgrade itself doesn't need the package in the pod, only the image. So a
      // pod that can't get it (no route to the download URL, no space) must not block the upgrade.
      log.warn(
          "Skipping the gflags check against DB version {}: could not put it on pod {}",
          taskParams().ybSoftwareVersion,
          validatorNode.nodeName,
          e);
    }
  }

  // Prefers a live node, as a retried upgrade can have a tserver down.
  private static NodeDetails pickValidatorNode(Universe universe) {
    return universe.getTServersInPrimaryCluster().stream()
        .filter(n -> n.cloudInfo != null && n.cloudInfo.private_ip != null)
        .min(
            Comparator.comparing((NodeDetails n) -> n.state != NodeState.Live)
                .thenComparing(NodeDetails::getNodeName))
        .orElseThrow(
            () ->
                new PlatformServiceException(
                    BAD_REQUEST, "No tserver in the primary cluster to validate gflags on"));
  }

  // The target version may know the flags staged with undefok, and then it checks them too.
  @Override
  protected Map<String, String> filterUndefokFlags(Map<String, String> gflags) {
    return gflags;
  }

  @Override
  protected Map<String, String> validateGFlagsWithYBServerBinary(
      Map<String, String> gflags,
      Universe universe,
      ServerType serverType,
      NodeDetails node,
      Map<String, GFlagDetails> gflagMeta) {
    return super.validateGFlagsWithYBServerBinary(
        gflags, universe, serverType, validatorNode, gflagMeta);
  }

  @Override
  protected String getYbServerBinaryPath(
      Universe universe, ServerType serverType, NodeDetails node) {
    return installDir + (serverType == ServerType.MASTER ? "/bin/yb-master" : "/bin/yb-tserver");
  }

  @Override
  protected void onValidationFailure(boolean hasRejections, String errorMsg) {
    String version = taskParams().ybSoftwareVersion;
    super.onValidationFailure(
        hasRejections,
        hasRejections
            ? String.format(
                "DB version %s does not accept the universe's gflags. Change them before upgrading."
                    + " %s",
                version, errorMsg)
            : String.format(
                "Could not check the universe's gflags against DB version %s. To upgrade without"
                    + " this check, set the runtime config %s to true. %s",
                version, GlobalConfKeys.skipRuntimeGflagValidation.getKey(), errorMsg));
  }
}
