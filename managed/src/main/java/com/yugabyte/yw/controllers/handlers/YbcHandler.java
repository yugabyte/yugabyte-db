// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.controllers.handlers;

import static play.mvc.Http.Status.BAD_REQUEST;

import com.google.inject.Inject;
import com.google.inject.Singleton;
import com.yugabyte.yw.commissioner.Commissioner;
import com.yugabyte.yw.common.CustomerTaskManager;
import com.yugabyte.yw.common.PlatformServiceException;
import com.yugabyte.yw.common.Util;
import com.yugabyte.yw.common.backuprestore.ybc.YbcManager;
import com.yugabyte.yw.common.config.GlobalConfKeys;
import com.yugabyte.yw.common.config.RuntimeConfGetter;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams;
import com.yugabyte.yw.forms.UniverseTaskParams;
import com.yugabyte.yw.forms.YbcGflagsTaskParams;
import com.yugabyte.yw.forms.YbcThrottleTaskParams;
import com.yugabyte.yw.models.Customer;
import com.yugabyte.yw.models.CustomerTask;
import com.yugabyte.yw.models.Universe;
import com.yugabyte.yw.models.helpers.NodeDetails;
import com.yugabyte.yw.models.helpers.TaskType;
import java.util.UUID;
import org.apache.commons.lang3.StringUtils;
import org.slf4j.Logger;
import org.slf4j.LoggerFactory;

@Singleton
public class YbcHandler {

  private static final Logger LOG = LoggerFactory.getLogger(YbcHandler.class);

  @Inject private Commissioner commissioner;

  @Inject private YbcManager ybcManager;

  @Inject private RuntimeConfGetter confGetter;

  public UUID disable(UUID customerUUID, UUID universeUUID) {
    Customer customer = Customer.getOrBadRequest(customerUUID);
    Universe universe = Universe.getOrBadRequest(universeUUID, customer);

    UniverseDefinitionTaskParams universeDetails = universe.getUniverseDetails();
    if (!universeDetails.isEnableYbc() || !universeDetails.isYbcInstalled()) {
      throw new PlatformServiceException(
          BAD_REQUEST, "Ybc is either not installed or enabled on universe: " + universeUUID);
    }

    if (universe.nodesInTransit()) {
      throw new PlatformServiceException(
          BAD_REQUEST,
          "Cannot disable ybc on universe "
              + universe.getUniverseUUID()
              + " as it has nodes in one of "
              + NodeDetails.IN_TRANSIT_STATES
              + " states.");
    }

    UniverseTaskParams taskParams = new UniverseTaskParams();
    taskParams.setUniverseUUID(universeUUID);
    UUID taskUUID = commissioner.submit(TaskType.DisableYbc, taskParams);
    LOG.info(
        "Saved task uuid {} in customer tasks for Disabling Ybc {} for universe {}.",
        taskUUID,
        universeUUID);
    CustomerTask.create(
        customer,
        universeUUID,
        taskUUID,
        CustomerTask.TargetType.Universe,
        CustomerTask.TaskType.DisableYbc,
        universe.getName());
    return taskUUID;
  }

  public UUID upgrade(UUID customerUUID, UUID universeUUID, String ybcVersion) {
    Customer customer = Customer.getOrBadRequest(customerUUID);
    Universe universe = Universe.getOrBadRequest(universeUUID, customer);
    UniverseDefinitionTaskParams universeDetails = universe.getUniverseDetails();

    if (!universeDetails.isYbcInstalled() || !universeDetails.isEnableYbc()) {
      throw new PlatformServiceException(
          BAD_REQUEST, "Ybc is either not installed or enabled on universe: " + universeUUID);
    }

    if (universe.nodesInTransit()) {
      throw new PlatformServiceException(
          BAD_REQUEST,
          "Cannot perform a ybc upgrade on universe "
              + universe.getUniverseUUID()
              + " as it has nodes in one of "
              + NodeDetails.IN_TRANSIT_STATES
              + " states.");
    }

    if (universeDetails.getPrimaryCluster().userIntent.isUseYbdbInbuiltYbc()) {
      throw new PlatformServiceException(
          BAD_REQUEST,
          "Cannot upgrade YB-Controller on universe "
              + universeUUID
              + " as it uses YBDB inbuilt YB-Controller.");
    }

    String targetYbcVersion = ybcManager.getStableYbcVersion();
    if (!StringUtils.isEmpty(ybcVersion)) {
      targetYbcVersion = ybcVersion;
    }

    if (StringUtils.equals(universeDetails.getYbcSoftwareVersion(), targetYbcVersion)) {
      throw new PlatformServiceException(
          BAD_REQUEST,
          "Ybc version " + targetYbcVersion + " is already present on universe " + universeUUID);
    }

    UniverseDefinitionTaskParams taskParams = universe.getUniverseDetails();
    taskParams.setUniverseUUID(universeUUID);
    taskParams.setYbcSoftwareVersion(targetYbcVersion);
    UUID taskUUID = commissioner.submit(TaskType.UpgradeUniverseYbc, taskParams);
    LOG.info(
        "Saved task uuid {} in customer tasks for upgrading Ybc {} for universe {}.",
        taskUUID,
        universeUUID);
    CustomerTask.create(
        customer,
        universeUUID,
        taskUUID,
        CustomerTask.TargetType.Universe,
        CustomerTask.TaskType.UpgradeUniverseYbc,
        universe.getName());
    return taskUUID;
  }

  public UUID install(UUID customerUUID, UUID universeUUID, String ybcVersion) {
    Customer customer = Customer.getOrBadRequest(customerUUID);
    Universe universe = Universe.getOrBadRequest(universeUUID, customer);

    if (universe.nodesInTransit()) {
      throw new PlatformServiceException(
          BAD_REQUEST,
          "Cannot perform a ybc installation on universe "
              + universe.getUniverseUUID()
              + " as it has nodes in one of "
              + NodeDetails.IN_TRANSIT_STATES
              + " states.");
    }

    String targetYbcVersion = ybcManager.getStableYbcVersion();
    if (!StringUtils.isEmpty(ybcVersion)) {
      targetYbcVersion = ybcVersion;
    }

    if (Util.compareYbVersions(
            universe.getUniverseDetails().getPrimaryCluster().userIntent.ybSoftwareVersion,
            confGetter.getGlobalConf(GlobalConfKeys.ybcCompatibleDbVersion),
            true)
        < 0) {
      throw new PlatformServiceException(
          BAD_REQUEST,
          "Cannot install universe with DB version lower than "
              + confGetter.getGlobalConf(GlobalConfKeys.ybcCompatibleDbVersion));
    }

    UniverseDefinitionTaskParams taskParams = universe.getUniverseDetails();
    taskParams.setUniverseUUID(universeUUID);
    taskParams.setYbcSoftwareVersion(targetYbcVersion);
    UUID taskUUID = commissioner.submit(TaskType.InstallYbcSoftware, taskParams);
    LOG.info(
        "Saved task uuid {} in customer tasks for installing Ybc {} for universe {}.",
        taskUUID,
        universeUUID);
    CustomerTask.create(
        customer,
        universeUUID,
        taskUUID,
        CustomerTask.TargetType.Universe,
        CustomerTask.TaskType.InstallYbcSoftware,
        universe.getName());
    return taskUUID;
  }

  public UUID upgradeYbcGflags(
      UUID customerUUID, UUID universeUUID, YbcGflagsTaskParams taskParams) {
    Customer customer = Customer.getOrBadRequest(customerUUID);
    Universe universe = Universe.getOrBadRequest(universeUUID, customer);
    taskParams.setUniverseUUID(universeUUID);
    taskParams.customerUUID = customerUUID;
    taskParams.verifyParams(universe, true /* isFirstTry */);
    boolean isK8s = Util.isKubernetesBasedUniverse(universe);
    UUID taskUUID =
        commissioner.submit(
            isK8s ? TaskType.UpgradeKubernetesYbcGFlags : TaskType.UpgradeYbcGFlags, taskParams);
    CustomerTask.TaskType customerTaskType =
        isK8s
            ? CustomerTask.TaskType.UpgradeKubernetesYbcGFlags
            : CustomerTask.TaskType.UpgradeYbcGFlags;
    CustomerTask.create(
        customer,
        universeUUID,
        taskUUID,
        CustomerTask.TargetType.Universe,
        customerTaskType,
        universe.getName(),
        CustomerTaskManager.getCustomTaskName(customerTaskType, taskParams, null));
    return taskUUID;
  }

  public UUID createSetThrottleParamsTask(
      UUID customerUUID, UUID universeUUID, YbcThrottleTaskParams taskParams) {
    Customer customer = Customer.getOrBadRequest(customerUUID);
    Universe universe = Universe.getOrBadRequest(universeUUID, customer);
    taskParams.verifyParams(universe, true /* isFirstTry */);
    boolean isK8s = Util.isKubernetesBasedUniverse(universe);
    UUID taskUUID =
        commissioner.submit(
            isK8s ? TaskType.UpdateK8sYbcThrottleFlags : TaskType.UpdateYbcThrottleFlags,
            taskParams);
    CustomerTask.TaskType customerTaskType =
        isK8s
            ? CustomerTask.TaskType.UpdateK8sYbcThrottleFlags
            : CustomerTask.TaskType.UpdateYbcThrottleFlags;
    CustomerTask.create(
        customer,
        universeUUID,
        taskUUID,
        CustomerTask.TargetType.Universe,
        customerTaskType,
        universe.getName(),
        CustomerTaskManager.getCustomTaskName(customerTaskType, taskParams, null));
    return taskUUID;
  }
}
