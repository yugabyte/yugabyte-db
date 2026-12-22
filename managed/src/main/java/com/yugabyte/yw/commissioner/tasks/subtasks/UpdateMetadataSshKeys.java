// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.commissioner.tasks.subtasks;

import com.yugabyte.yw.commissioner.BaseTaskDependencies;
import com.yugabyte.yw.commissioner.tasks.params.NodeTaskParams;
import com.yugabyte.yw.common.NodeManager;
import javax.inject.Inject;
import lombok.extern.slf4j.Slf4j;

/**
 * Makes a GCP instance's ssh-keys metadata follow an access key rotation. The guest agent installs
 * that metadata onto every boot disk the instance gets, including the new one from a VM image
 * upgrade, which is made from the image and has no other keys.
 */
@Slf4j
public class UpdateMetadataSshKeys extends NodeTaskBase {

  @Inject
  protected UpdateMetadataSshKeys(BaseTaskDependencies baseTaskDependencies) {
    super(baseTaskDependencies);
  }

  public static class Params extends NodeTaskParams {
    // Added for every user that has oldPublicKey in the metadata, or for sshUser if none does.
    public String addPublicKey;
    public String oldPublicKey;
    public String sshUser;
    // Removed for every user.
    public String removePublicKey;
  }

  @Override
  protected Params taskParams() {
    return (Params) taskParams;
  }

  @Override
  public void run() {
    log.info("Running {}", getName());
    getNodeManager()
        .nodeCommand(NodeManager.NodeCommandType.Update_Metadata_Ssh_Keys, taskParams())
        .processErrors();
  }
}
