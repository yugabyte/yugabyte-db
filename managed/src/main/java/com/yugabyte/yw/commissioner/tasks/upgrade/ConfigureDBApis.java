// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.commissioner.tasks.upgrade;

import com.google.inject.Inject;
import com.yugabyte.yw.cloud.CloudAPI;
import com.yugabyte.yw.commissioner.BaseTaskDependencies;
import com.yugabyte.yw.commissioner.Common.CloudType;
import com.yugabyte.yw.commissioner.ITask.Abortable;
import com.yugabyte.yw.commissioner.ITask.PrechecksOnly;
import com.yugabyte.yw.commissioner.UpgradeTaskBase;
import com.yugabyte.yw.commissioner.UserTaskDetails.SubTaskGroupType;
import com.yugabyte.yw.commissioner.tasks.subtasks.AnsibleConfigureServers;
import com.yugabyte.yw.commissioner.tasks.subtasks.ManageLoadBalancerGroup;
import com.yugabyte.yw.common.aeon.AeonMetricsExport;
import com.yugabyte.yw.common.audit.otel.OtelCollectorUtil;
import com.yugabyte.yw.common.config.UniverseConfKeys;
import com.yugabyte.yw.common.export.TelemetryConfig;
import com.yugabyte.yw.common.gflags.GFlagsUtil;
import com.yugabyte.yw.common.gflags.SpecificGFlags;
import com.yugabyte.yw.common.utils.ManagedLoadBalancerUtil;
import com.yugabyte.yw.forms.ConfigureDBApiParams;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams.Cluster;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams.UserIntent;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams.UserIntent.MultiTenancyConfig;
import com.yugabyte.yw.forms.UniverseTaskParams.CommunicationPorts;
import com.yugabyte.yw.models.Universe;
import com.yugabyte.yw.models.helpers.NodeDetails;
import com.yugabyte.yw.models.helpers.NodeDetails.NodeState;
import java.util.HashSet;
import java.util.LinkedHashSet;
import java.util.List;
import java.util.Map;
import java.util.Set;
import java.util.function.Predicate;
import java.util.stream.Collectors;
import lombok.extern.slf4j.Slf4j;

@Slf4j
@Abortable
@PrechecksOnly
public class ConfigureDBApis extends UpgradeTaskBase {

  private final CloudAPI.Factory cloudAPIFactory;
  private final AeonMetricsExport aeonMetricsExport;

  @Inject
  protected ConfigureDBApis(
      BaseTaskDependencies baseTaskDependencies,
      CloudAPI.Factory cloudAPIFactory,
      AeonMetricsExport aeonMetricsExport) {
    super(baseTaskDependencies);
    this.cloudAPIFactory = cloudAPIFactory;
    this.aeonMetricsExport = aeonMetricsExport;
  }

  @Override
  public void validateParams(boolean isFirstTry) {
    super.validateParams(isFirstTry);
    if (!isFirstTry) {
      return;
    }
    // The task ensures the load balancers with the new ports last, after the rolling restart.
    Universe universe = getUniverse();
    for (Cluster cluster : universe.getUniverseDetails().clusters) {
      List<Integer> ports =
          ManageLoadBalancerGroup.getForwardedPorts(
              targetUserIntent(cluster), taskParams().communicationPorts);
      if (ManagedLoadBalancerUtil.isEnabled(cluster)
          && !ports.equals(
              ManageLoadBalancerGroup.getForwardedPorts(
                  cluster.userIntent, universe.getUniverseDetails().communicationPorts))) {
        ManagedLoadBalancerUtil.validatePorts(universe, cluster, ports, cloudAPIFactory);
      }
    }
  }

  @Override
  protected ConfigureDBApiParams taskParams() {
    return (ConfigureDBApiParams) taskParams;
  }

  @Override
  public SubTaskGroupType getTaskSubGroupType() {
    return SubTaskGroupType.ConfigureDBApis;
  }

  @Override
  public NodeState getNodeState() {
    return NodeState.ConfigureDBApis;
  }

  @Override
  protected void createPrecheckTasks(Universe universe) {
    super.createPrecheckTasks(universe);
    addBasicPrecheckTasks();
    // When enabling multi-tenancy QoS on an on-prem universe, verify at precheck time that the
    // yugabyte-db CPU cgroup has been configured on each node. For non-onprem providers the same
    // condition is enforced up-front via userIntent.isCpuCgroupConfigured() in verifyParams.
    MultiTenancyConfig mtConfig = taskParams().multiTenancy;
    if (mtConfig != null
        && mtConfig.isEnableQos()
        && taskParams().hasMultiTenancyChange(universe)
        && !universe.getUniverseDetails().getPrimaryCluster().userIntent.isQosEnabled()) {
      if (confGetter.getConfForScope(universe, UniverseConfKeys.skipCpuCgroupCheck)) {
        log.debug(
            "Skipping CPU cgroup precheck; yb.universe.skip_cpu_cgroup_check is true for "
                + "universe {}",
            universe.getUniverseUUID());
      } else {
        List<NodeDetails> onpremNodes =
            universe.getNodes().stream()
                .filter(node -> node.placementUuid != null && node.isTserver)
                .filter(
                    node -> {
                      Cluster cluster =
                          universe.getUniverseDetails().getClusterByUuid(node.placementUuid);
                      return cluster != null
                          && cluster.getProviderCloudType(node) == CloudType.onprem;
                    })
                .collect(Collectors.toList());
        if (!onpremNodes.isEmpty()) {
          createCheckCpuCgroupTask(onpremNodes)
              .setSubTaskGroupType(SubTaskGroupType.PreflightChecks);
        }
      }
    }
  }

  @Override
  protected MastersAndTservers calculateNodesToBeRestarted() {
    return fetchNodes(taskParams().upgradeOption);
  }

  @Override
  public void run() {
    runUpgrade(
        () -> {
          Universe universe = getUniverse();

          // Drop system_platform tables while disabling YSQL.
          if (!taskParams().enableYSQL
              && universe.getUniverseDetails().getPrimaryCluster().userIntent.enableYSQL) {
            createDropSystemPlatformDBTablesTask(universe, getTaskSubGroupType());
          }

          // Reset password to default before disable.
          createResetAPIPasswordTask(taskParams(), getTaskSubGroupType());

          createTaskToConfigureApiThroughRollingGFlagsUpgrade(universe);

          createUpdateUniverseCommunicationPortsTask(taskParams().communicationPorts)
              .setSubTaskGroupType(getTaskSubGroupType());
          // Update user intent details regarding apis in universe details.
          createUpdateDBApiDetailsTask(
                  taskParams().enableYSQL,
                  taskParams().enableYSQLAuth,
                  taskParams().enableConnectionPooling,
                  taskParams().connectionPoolingGflags,
                  taskParams().enableYCQL,
                  taskParams().enableYCQLAuth)
              .setSubTaskGroupType(getTaskSubGroupType());
          // update password from default to new custom password.
          createUpdateAPIPasswordTask(taskParams(), getTaskSubGroupType());

          // Handle multi-tenancy change.
          MultiTenancyConfig mtConfig = taskParams().multiTenancy;
          if (mtConfig != null && taskParams().hasMultiTenancyChange(universe)) {
            log.info(
                "Configuring multi-tenancy QoS for universe {}", taskParams().getUniverseUUID());
            LinkedHashSet<NodeDetails> nodesToUpdate =
                toOrderedSet(getNodesToBeRestarted().asPair());
            createRollingNodesUpgradeTaskFlow(
                (nodes, processTypes) -> {
                  Map<String, NodeDetails> nodesByName =
                      nodes.stream().collect(Collectors.toMap(NodeDetails::getNodeName, n -> n));
                  for (ServerType processType : processTypes) {
                    if (processType.equals(ServerType.MASTER)
                        || processType.equals(ServerType.TSERVER)) {
                      createGFlagsOverrideTasks(
                          nodes,
                          processType,
                          params -> {
                            // The override params are built from the universe as it was before
                            // this task, and the conf file is rewritten whole. Carry the API
                            // settings applied above, or this restart reverts them (e.g.
                            // ysql_enable_auth back to false).
                            applyTargetApiSettings(
                                params, nodesByName.get(params.nodeName), processType, universe);
                            params.gflags.put(
                                GFlagsUtil.ENABLE_QOS, mtConfig.isEnableQos() ? "true" : "false");
                            if (mtConfig.getQosMaxDbCount() != null) {
                              params.gflags.put(
                                  GFlagsUtil.QOS_MAX_DB_COUNT,
                                  mtConfig.getQosMaxDbCount().toString());
                            }
                            if (mtConfig.getQosMaxDbCpuPercent() != null) {
                              params.gflags.put(
                                  GFlagsUtil.QOS_MAX_DB_CPU_PERCENT,
                                  mtConfig.getQosMaxDbCpuPercent().toString());
                            }
                            // Set cgroupSize to null if QoS is enabled
                            if (mtConfig.isEnableQos()) {
                              params.cgroupSize = 0;
                            }
                          });
                    }
                  }
                },
                nodesToUpdate,
                DEFAULT_CONTEXT,
                taskParams().isYbcInstalled());
            createPersistMultiTenancyTask(mtConfig).setSubTaskGroupType(getTaskSubGroupType());
          }

          // The load balancers forward the API ports, which these subtasks read when they run.
          // Last,
          // so a load balancer error can't leave auth on with the default password.
          UniverseDefinitionTaskParams details = universe.getUniverseDetails();
          for (Cluster cluster : details.clusters) {
            createEnsureManagedLoadBalancerTasks(cluster);
          }
          createManageLoadBalancerTasks(createLoadBalancerMap(details, null, null, null));
          // Ensure gives a load balancer deleted outside YBA a new address, which the certs must
          // name.
          Set<String> lbCertNodes =
              getLoadBalancerCertNodes(details, ManagedLoadBalancerUtil::isEnabled);
          if (!lbCertNodes.isEmpty()) {
            Predicate<String> isLbCertStale = isLoadBalancerCertStale();
            createLoadBalancerCertCopyTasks(lbCertNodes, isLbCertStale);
            createRebindProxiesTasks(Set.of(), lbCertNodes, isLbCertStale);
          }
        });
  }

  // universe must be the one passed to createTaskToConfigureApiThroughRollingGFlagsUpgrade, whose
  // clusters carry the connection pooling gflags merged in there.
  private void applyTargetApiSettings(
      AnsibleConfigureServers.Params params,
      NodeDetails node,
      ServerType processType,
      Universe universe) {
    Cluster cluster = universe.getUniverseDetails().getClusterByUuid(node.placementUuid);
    UserIntent targetIntent = targetUserIntent(cluster);
    params.enableYSQL = targetIntent.enableYSQL;
    params.enableYSQLAuth = targetIntent.enableYSQLAuth;
    params.enableConnectionPooling = targetIntent.enableConnectionPooling;
    params.enableYCQL = targetIntent.enableYCQL;
    params.enableYCQLAuth = targetIntent.enableYCQLAuth;
    params.communicationPorts = taskParams().communicationPorts;
    params.overrideNodePorts = true;
    params.gflags =
        GFlagsUtil.getGFlagsForNode(
            node, processType, cluster, universe.getUniverseDetails().clusters);
  }

  // Both restart steps take the requested API state from here, so they can't disagree about it.
  private UserIntent targetUserIntent(Cluster cluster) {
    UserIntent userIntent = cluster.userIntent.clone();
    userIntent.enableYSQL = taskParams().enableYSQL;
    userIntent.enableYSQLAuth = taskParams().enableYSQLAuth;
    userIntent.enableConnectionPooling = taskParams().enableConnectionPooling;
    userIntent.enableYCQL = taskParams().enableYCQL;
    userIntent.enableYCQLAuth = taskParams().enableYCQLAuth;
    return userIntent;
  }

  private void createTaskToConfigureApiThroughRollingGFlagsUpgrade(Universe universe) {
    List<UniverseDefinitionTaskParams.Cluster> currClusters =
        universe.getUniverseDetails().clusters;
    Universe targetUniverseState = getUniverse();
    for (UniverseDefinitionTaskParams.Cluster currentCluster :
        universe.getUniverseDetails().clusters) {
      // Update each cluster's user intent in the target universe state.
      UserIntent userIntent = targetUserIntent(currentCluster);
      currentCluster.userIntent.specificGFlags =
          SpecificGFlags.combine(
              userIntent.specificGFlags,
              taskParams()
                  .connectionPoolingGflags
                  .getOrDefault(currentCluster.uuid, new SpecificGFlags()));
      targetUniverseState.getUniverseDetails().getClusterByUuid(currentCluster.uuid).userIntent =
          userIntent;
      // Update the communication ports in the universe details.
      targetUniverseState.getUniverseDetails().communicationPorts = taskParams().communicationPorts;
      targetUniverseState
          .getNodes()
          .forEach(
              node ->
                  CommunicationPorts.setCommunicationPorts(taskParams().communicationPorts, node));

      List<NodeDetails> masterNodes =
          universe.getMasters().stream()
              .filter(n -> n.placementUuid.equals(currentCluster.uuid))
              .collect(Collectors.toList());
      List<NodeDetails> tserverNodes =
          universe.getTServers().stream()
              .filter(n -> n.placementUuid.equals(currentCluster.uuid))
              .collect(Collectors.toList());
      createRollingUpgradeTaskFlow(
          (nodes, processTypes) -> {
            // In case of rolling restart, we only deal with one node at a time.
            createServerConfFileUpdateTasks(
                userIntent,
                nodes,
                processTypes,
                currentCluster,
                currClusters,
                currentCluster,
                currClusters,
                taskParams().communicationPorts);
            if (processTypes.size() == 1 && processTypes.contains(ServerType.TSERVER)) {
              Set<String> nodeNames = new HashSet<>(nodes.size());
              // TODO Proper fix needed. These fields in the node are used to check if WaitForServer
              // (YSQLSERVER) should be called in createRollingUpgradeTaskFlow method. So, they need
              // to be set in memory as well.
              nodes.forEach(
                  n -> {
                    n.isYqlServer = taskParams().enableYCQL;
                    n.isYsqlServer = taskParams().enableYSQL;
                    CommunicationPorts.setCommunicationPorts(taskParams().communicationPorts, n);
                    nodeNames.add(n.getNodeName());
                  });
              createUpdateUniverseFieldsTask(
                      u ->
                          u.getNodes().stream()
                              .filter(n -> nodeNames.contains(n.getNodeName()))
                              .forEach(
                                  n -> {
                                    n.isYqlServer = taskParams().enableYCQL;
                                    n.isYsqlServer = taskParams().enableYSQL;
                                    CommunicationPorts.setCommunicationPorts(
                                        taskParams().communicationPorts, n);
                                  }))
                  .setSubTaskGroupType(getTaskSubGroupType());
              // The collector's scrape targets come from the node's API flags and ports, which
              // changed above. Regenerate its config from the updated node. This runs before the
              // tserver restart (runBeforeStopping), so a newly enabled API or new port fails to
              // scrape only until the restart, when every target on the node is down anyway.
              TelemetryConfig telemetryConfig =
                  OtelCollectorUtil.getCurrentTelemetryConfig(universe);
              if (universe.getUniverseDetails().otelCollectorEnabled
                  && (OtelCollectorUtil.isMetricsExportEnabledInUniverse(
                          telemetryConfig.getMetricsExportConfig())
                      || aeonMetricsExport.isOn(universe))) {
                createManageOtelCollectorTasks(
                    userIntent,
                    nodes,
                    false,
                    telemetryConfig,
                    node ->
                        GFlagsUtil.getGFlagsForNode(
                            node, ServerType.TSERVER, currentCluster, currClusters));
              }
            }
          },
          masterNodes,
          tserverNodes,
          // Passing user intent as part of uprgade context as in ysql server check
          // we connect to ysqlsh. For ysqlsh connection we use socket when auth is enabled.
          // and local ip when auth is disabled. But here since we are toggling the auth, the user
          // intent fetched during runtime will not be correct as universe details are not updated
          // upto this point so passing the new expected user intent as part of the
          // waitForServer(YSQL sevrver check) in params.
          UpgradeContext.builder()
              .runBeforeStopping(true)
              .targetUniverseState(targetUniverseState)
              .build(),
          universe.isYbcEnabled());
    }
  }
}
