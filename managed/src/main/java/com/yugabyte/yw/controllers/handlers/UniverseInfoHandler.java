/*
 * Copyright 2021 YugabyteDB, Inc. and Contributors
 *
 * Licensed under the Polyform Free Trial License 1.0.0 (the "License"); you
 * may not use this file except in compliance with the License. You
 * may obtain a copy of the License at
 *
 * http://github.com/YugaByte/yugabyte-db/blob/master/licenses/POLYFORM-FREE-TRIAL-LICENSE-1.0.0.txt
 */

package com.yugabyte.yw.controllers.handlers;

import static com.yugabyte.yw.common.SwamperHelper.getScrapeIntervalSeconds;
import static play.mvc.Http.Status.BAD_REQUEST;
import static play.mvc.Http.Status.INTERNAL_SERVER_ERROR;
import static play.mvc.Http.Status.NOT_FOUND;
import static play.mvc.Http.Status.SERVICE_UNAVAILABLE;

import com.fasterxml.jackson.databind.JsonNode;
import com.fasterxml.jackson.databind.node.ObjectNode;
import com.google.common.net.HostAndPort;
import com.google.inject.Inject;
import com.yugabyte.yw.cloud.UniverseResourceDetails;
import com.yugabyte.yw.cloud.UniverseResourceDetails.Context;
import com.yugabyte.yw.commissioner.Common.CloudType;
import com.yugabyte.yw.commissioner.HealthChecker;
import com.yugabyte.yw.common.AWSUtil;
import com.yugabyte.yw.common.AZUtil;
import com.yugabyte.yw.common.DeltaEvaluator;
import com.yugabyte.yw.common.GCPUtil;
import com.yugabyte.yw.common.NodeUniverseManager;
import com.yugabyte.yw.common.PlatformServiceException;
import com.yugabyte.yw.common.UniverseInterruptionResult;
import com.yugabyte.yw.common.Util;
import com.yugabyte.yw.common.config.RuntimeConfGetter;
import com.yugabyte.yw.common.config.RuntimeConfigFactory;
import com.yugabyte.yw.common.config.UniverseConfKeys;
import com.yugabyte.yw.common.services.YBClientService;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams;
import com.yugabyte.yw.metrics.MetricQueryHelper;
import com.yugabyte.yw.metrics.MetricQueryResponse;
import com.yugabyte.yw.models.Customer;
import com.yugabyte.yw.models.HealthCheck;
import com.yugabyte.yw.models.HealthCheck.Details;
import com.yugabyte.yw.models.MasterInfo;
import com.yugabyte.yw.models.Provider;
import com.yugabyte.yw.models.Universe;
import com.yugabyte.yw.models.helpers.NodeDetails;
import com.yugabyte.yw.models.helpers.NodeDetails.NodeState;
import com.yugabyte.yw.models.helpers.StateTransitionDetails;
import com.yugabyte.yw.queries.QueryHelper;
import java.nio.file.Path;
import java.time.Duration;
import java.util.ArrayList;
import java.util.Collections;
import java.util.HashMap;
import java.util.HashSet;
import java.util.List;
import java.util.Map;
import java.util.Objects;
import java.util.Optional;
import java.util.Set;
import java.util.UUID;
import java.util.concurrent.RejectedExecutionException;
import java.util.function.Function;
import java.util.stream.Collectors;
import javax.annotation.Nullable;
import javax.inject.Singleton;
import lombok.extern.slf4j.Slf4j;
import org.apache.commons.collections4.CollectionUtils;
import org.yb.client.GetMasterRegistrationResponse;
import org.yb.client.YBClientApi;
import play.libs.Json;

@Slf4j
@Singleton
public class UniverseInfoHandler {

  // Written by the node health check (node_health.py).
  private static final String YSQL_CONNECT_METRIC = "yb_node_ysql_connect";
  private static final String INTERNAL_YSQL_CONNECT_METRIC = "yb_node_internal_ysql_connect";

  @Inject private MetricQueryHelper metricQueryHelper;
  @Inject private QueryHelper queryHelper;
  @Inject private RuntimeConfigFactory runtimeConfigFactory;
  @Inject private RuntimeConfGetter confGetter;
  @Inject private YBClientService ybService;
  @Inject private NodeUniverseManager nodeUniverseManager;
  @Inject private HealthChecker healthChecker;
  @Inject private AWSUtil awsUtil;
  @Inject private AZUtil azUtil;
  @Inject private GCPUtil gcpUtil;

  public UniverseResourceDetails getUniverseResources(
      Customer customer, UniverseDefinitionTaskParams taskParams) {
    return getUniverseResources(customer, taskParams, null, true);
  }

  public UniverseResourceDetails getUniverseResources(
      Customer customer,
      UniverseDefinitionTaskParams taskParams,
      @Nullable UniverseDefinitionTaskParams.ClusterType clusterType,
      boolean priceForAllNodes) {
    return UniverseResourceDetails.create(
        Optional.empty(),
        getNodes(clusterType, taskParams),
        taskParams,
        resourceContext(customer, taskParams),
        priceForAllNodes);
  }

  public Map<UUID, UniverseResourceDetails> getUniverseResourcesPerProvider(
      Customer customer, UniverseDefinitionTaskParams taskParams) {
    return getUniverseResourcesPerProvider(customer, taskParams, null);
  }

  public Map<UUID, UniverseResourceDetails> getUniverseResourcesPerProvider(
      Customer customer,
      UniverseDefinitionTaskParams taskParams,
      @Nullable UniverseDefinitionTaskParams.ClusterType clusterType) {
    return UniverseResourceDetails.createPerProvider(
        getNodes(clusterType, taskParams), taskParams, resourceContext(customer, taskParams));
  }

  private Set<NodeDetails> getNodes(
      @Nullable UniverseDefinitionTaskParams.ClusterType clusterType,
      UniverseDefinitionTaskParams taskParams) {
    if (clusterType == null) {
      return taskParams.nodeDetailsSet;
    }
    if (clusterType == UniverseDefinitionTaskParams.ClusterType.ASYNC) {
      if (!CollectionUtils.isEmpty(taskParams.getReadOnlyClusters())) {
        return taskParams.getNodesInCluster(taskParams.getReadOnlyClusters().get(0).uuid);
      } else {
        throw new PlatformServiceException(
            BAD_REQUEST, "The universe " + taskParams.getUniverseUUID() + " has no async replica");
      }
    }
    return taskParams.getNodesInCluster(taskParams.getPrimaryCluster().uuid);
  }

  private Context resourceContext(Customer customer, UniverseDefinitionTaskParams taskParams) {
    return new Context(runtimeConfigFactory.globalRuntimeConf(), customer, taskParams, true);
  }

  public List<UniverseResourceDetails> universeListCost(Customer customer) {
    Set<Universe> universeSet = customer.getUniverses();
    if (CollectionUtils.isEmpty(universeSet)) {
      return Collections.emptyList();
    }
    List<UniverseDefinitionTaskParams> taskParamsList =
        universeSet.stream().map(Universe::getUniverseDetails).collect(Collectors.toList());
    List<UniverseResourceDetails> response = new ArrayList<>(universeSet.size());
    Context context =
        new Context(runtimeConfigFactory.globalRuntimeConf(), customer, taskParamsList);
    for (Universe universe : universeSet) {
      try {
        response.add(
            UniverseResourceDetails.create(
                Optional.empty(),
                universe.getNodes(),
                universe.getUniverseDetails(),
                context,
                true));
      } catch (Exception e) {
        log.error(
            "Could not add cost details for Universe with UUID: " + universe.getUniverseUUID());
      }
    }
    return response;
  }

  public JsonNode status(Universe universe) {
    JsonNode result;
    try {

      result = getUniverseAliveStatus(universe, metricQueryHelper);
    } catch (RuntimeException e) {
      // TODO(API) dig deeper and find root cause of RuntimeException
      throw new PlatformServiceException(BAD_REQUEST, e.getMessage());
    }
    if (result.has("error")) {
      throw new PlatformServiceException(BAD_REQUEST, result.get("error"));
    }
    return result;
  }

  public UniverseInterruptionResult spotUniverseStatus(Universe universe) {
    UniverseInterruptionResult result = new UniverseInterruptionResult(universe.getName());
    Function<NodeDetails, Provider> providerGetter = Util.getProviderGetter(universe);
    for (NodeDetails node : universe.getNodes()) {
      Provider provider = providerGetter.apply(node);
      switch (provider.getCloudCode()) {
        case aws:
          awsUtil.addSpotInstanceUniverseStatus(result, node, universe, provider);
          break;
        case gcp:
          gcpUtil.addSpotInstanceUniverseStatus(result, node, universe, provider);
          break;
        case azu:
          azUtil.addSpotInstanceUniverseStatus(result, node, universe, provider);
      }
    }

    return result;
  }

  public List<Details> healthCheck(UUID universeUUID) {
    return healthCheck(universeUUID, null);
  }

  public List<Details> healthCheck(UUID universeUUID, Integer limit) {
    List<Details> detailsList = new ArrayList<>();
    try {
      List<HealthCheck> checks = HealthCheck.getAll(universeUUID, limit);
      for (HealthCheck check : checks) {
        detailsList.add(check.getDetailsJson());
      }
    } catch (RuntimeException e) {
      // TODO(API) dig deeper and find root cause of RuntimeException
      throw new PlatformServiceException(BAD_REQUEST, e.getMessage());
    }
    return detailsList;
  }

  public void triggerHealthCheck(Customer customer, Universe universe) {
    // We do not OBSERVE the result of the checkSingleUniverse, we are just interested that
    // the health check result is queued.
    healthChecker.checkSingleUniverse(customer, universe);
  }

  public HostAndPort getMasterLeaderIP(Universe universe) {
    // Get and return Leader IP
    try (YBClientApi client = ybService.getUniverseClient(universe)) {
      HostAndPort leaderMasterHostAndPort = client.getLeaderMasterHostAndPort();
      if (leaderMasterHostAndPort == null) {
        throw new PlatformServiceException(
            BAD_REQUEST, "Leader master not found for universe " + universe.getUniverseUUID());
      }
      return leaderMasterHostAndPort;
    } catch (Exception e) {
      throw new PlatformServiceException(BAD_REQUEST, e.getMessage());
    }
  }

  public List<MasterInfo> getMasterInfos(Universe universe) {
    // Get and return Leader IP
    try (YBClientApi client = ybService.getUniverseClient(universe)) {
      List<GetMasterRegistrationResponse> masterRegistrationResponseList =
          client.getMasterRegistrationResponseList();
      if (masterRegistrationResponseList == null) {
        throw new PlatformServiceException(
            NOT_FOUND,
            "Cannot find master registration list for universe " + universe.getUniverseUUID());
      }
      return masterRegistrationResponseList.stream()
          .map(MasterInfo::convertFrom)
          .collect(Collectors.toList());
    } catch (Exception e) {
      throw new PlatformServiceException(BAD_REQUEST, e.getMessage());
    }
  }

  public JsonNode getLiveQuery(Universe universe) {
    JsonNode resultNode;
    try {
      resultNode = queryHelper.liveQueries(universe);
    } catch (RejectedExecutionException e) {
      log.error(e.getMessage(), e);
      throw new PlatformServiceException(SERVICE_UNAVAILABLE, e.getMessage());
    } catch (PlatformServiceException e) {
      throw e;
    } catch (Exception e) {
      log.error("Error retrieving queries for universe", e);
      throw new PlatformServiceException(INTERNAL_SERVER_ERROR, e.getMessage());
    }
    return resultNode;
  }

  public JsonNode getSlowQueries(Universe universe) {
    JsonNode resultNode;
    try {
      resultNode = queryHelper.slowQueries(universe);
    } catch (RejectedExecutionException e) {
      log.error(e.getMessage(), e);
      throw new PlatformServiceException(SERVICE_UNAVAILABLE, e.getMessage());
    } catch (IllegalArgumentException e) {
      log.error(e.getMessage(), e);
      throw new PlatformServiceException(BAD_REQUEST, e.getMessage());
    } catch (PlatformServiceException e) {
      throw e;
    } catch (Exception e) {
      log.error("Error retrieving queries for universe", e);
      throw new PlatformServiceException(INTERNAL_SERVER_ERROR, e.getMessage());
    }
    return resultNode;
  }

  public JsonNode resetSlowQueries(Universe universe) {
    try {
      return queryHelper.resetQueries(universe);
    } catch (RejectedExecutionException e) {
      log.error(e.getMessage(), e);
      throw new PlatformServiceException(SERVICE_UNAVAILABLE, e.getMessage());
    } catch (PlatformServiceException e) {
      throw e;
    } catch (Exception e) {
      log.error("Error resetting slow queries for universe", e);
      throw new PlatformServiceException(INTERNAL_SERVER_ERROR, e.getMessage());
    }
  }

  public Path downloadNodeLogs(
      Customer customer, Universe universe, NodeDetails node, Path targetFile) {
    nodeUniverseManager.downloadNodeLogs(node, universe, targetFile.toString());
    return targetFile;
  }

  public Path downloadNodeFile(
      Customer customer,
      Universe universe,
      NodeDetails node,
      String ybHomeDir,
      List<String> sourceNodeFile,
      Path targetFile) {
    nodeUniverseManager.downloadNodeFile(
        node, universe, ybHomeDir, sourceNodeFile, targetFile.toString());
    return targetFile;
  }

  /**
   * This method returns the state transition details for a given universe and state when the
   * universe is in the middle of a task. The state can be "source", "target", or "delta". Depending
   * on the state, it will return the old value, new value, or only the delta of the state
   * transition details.
   *
   * @param customerUUID the UUID of the customer
   * @param universeUUID the UUID of the universe
   * @param state the optional state of the transition ("source", "target", or "delta")
   * @return
   */
  public JsonNode getStateTransition(UUID customerUUID, UUID universeUUID, @Nullable String state) {
    Customer customer = Customer.getOrBadRequest(customerUUID);
    Universe universe = Universe.getOrBadRequest(universeUUID, customer);
    StateTransitionDetails details = universe.getStateTransitionDetails();
    if (Objects.equals("source", state)) {
      return details == null
          ? Json.toJson(universe.getUniverseDetails())
          : DeltaEvaluator.generateOldValue(details.getDelta());
    }
    if (Objects.equals("target", state)) {
      return details == null
          ? Json.toJson(universe.getUniverseDetails())
          : DeltaEvaluator.generateNewValue(details.getDelta());
    }
    if (Objects.equals("delta", state)) {
      return details == null
          ? Json.newObject()
          : DeltaEvaluator.generateOnlyDelta(details.getDelta());
    }
    return details == null ? Json.toJson(universe.getUniverseDetails()) : Json.toJson(details);
  }

  private JsonNode getUniverseAliveStatus(Universe universe, MetricQueryHelper metricQueryHelper) {
    List<MetricQueryResponse.Entry> values = new ArrayList<>();
    boolean queryError = false;
    long scrapeInterval = getScrapeIntervalSeconds(runtimeConfigFactory.staticApplicationConf());
    try {
      values =
          metricQueryHelper.queryDirect(
              "max_over_time(up{node_prefix=\""
                  + universe.getUniverseDetails().nodePrefix
                  + "\"}["
                  + (scrapeInterval * 2)
                  + "s])");
    } catch (RuntimeException re) {
      queryError = true;
      log.debug(
          "Error fetching node status from prometheus for universe {} ",
          universe.getUniverseUUID(),
          re);
    }

    // convert prom query results to Map<hostname -> Map<port -> liveness>>
    Map<String, Map<Integer, Boolean>> nodePortStatus = processNodeUpMetricValues(values);

    Set<String> ysqlUnavailableNodes =
        queryError ? Collections.emptySet() : getYsqlUnavailableNodes(universe, metricQueryHelper);

    // build JSON result node for master/tserver/node liveness
    JsonNode result =
        convertToNodeStatus(universe, queryError, nodePortStatus, ysqlUnavailableNodes);

    return result;
  }

  // The postmaster can hang while the tserver and the YSQL metrics endpoint stay up, so YSQL
  // liveness comes from the health check's ysqlsh results rather than from the 'up' metric.
  // A node counts as unavailable if any of its ysqlsh checks (client port or internal port)
  // failed every time in the window: with connection pooling, a failing client port makes YSQL
  // unusable even if the internal port answers.
  private Set<String> getYsqlUnavailableNodes(
      Universe universe, MetricQueryHelper metricQueryHelper) {
    Duration window =
        confGetter.getConfForScope(universe, UniverseConfKeys.ysqlUnavailableNodeStatusWindow);
    if (window.isZero() || window.isNegative()) {
      return Collections.emptySet();
    }
    String query =
        String.format(
            "min by (node_name) (max_over_time({__name__=~\"%s|%s\", universe_uuid=\"%s\"}[%ds]))",
            YSQL_CONNECT_METRIC,
            INTERNAL_YSQL_CONNECT_METRIC,
            universe.getUniverseUUID(),
            window.getSeconds());
    List<MetricQueryResponse.Entry> values;
    try {
      values = metricQueryHelper.queryDirect(query);
    } catch (RuntimeException re) {
      log.debug(
          "Error fetching YSQL connectivity from prometheus for universe {}",
          universe.getUniverseUUID(),
          re);
      return Collections.emptySet();
    }
    Set<String> result = new HashSet<>();
    for (MetricQueryResponse.Entry entry : values) {
      if (entry.labels == null
          || !entry.labels.containsKey("node_name")
          || CollectionUtils.isEmpty(entry.values)) {
        continue;
      }
      if (Util.doubleEquals(entry.values.get(0).getRight(), 0)) {
        result.add(entry.labels.get("node_name"));
      }
    }
    return result;
  }

  // Convert map { ip -> port -> boolean alive} to a JSON object that contains
  // node, master, tserver liveness
  private static JsonNode convertToNodeStatus(
      Universe universe,
      boolean queryError,
      Map<String, Map<Integer, Boolean>> nodePortStatus,
      Set<String> ysqlUnavailableNodes) {

    ObjectNode result = Json.newObject();
    result.put("universe_uuid", universe.getUniverseUUID().toString());
    for (final NodeDetails nodeDetails : universe.getNodes()) {

      Map<Integer, Boolean> portStatus =
          nodePortStatus.getOrDefault(nodeDetails.cloudInfo.private_ip, new HashMap<>());
      boolean masterStatus = portStatus.getOrDefault(nodeDetails.masterHttpPort, false);
      boolean tserverStatus = portStatus.getOrDefault(nodeDetails.tserverHttpPort, false);
      boolean nodeStatus = false;
      // check if k8s explicitly
      if (universe.getNodeDeploymentMode(nodeDetails).equals(CloudType.kubernetes)) {
        // in k8s, the master/tserver running means the pod is running
        nodeStatus =
            (nodeDetails.isMaster && masterStatus) || (nodeDetails.isTserver && tserverStatus);
      } else {
        nodeStatus = portStatus.getOrDefault(nodeDetails.nodeExporterPort, false);
      }
      if (!nodeStatus && nodeDetails.isActive()) {
        nodeDetails.state = queryError ? NodeState.MetricsUnavailable : NodeState.Unreachable;
      }

      ObjectNode nodeJson =
          Json.newObject()
              .put("tserver_alive", tserverStatus)
              .put("master_alive", masterStatus)
              // false only when a ysqlsh check failed for the whole window; true also when there
              // are no results, the window is 0, or the query fails
              .put("ysql_alive", !ysqlUnavailableNodes.contains(nodeDetails.nodeName))
              .put("node_status", nodeDetails.state.toString());
      result.set(nodeDetails.nodeName, nodeJson);
    }
    return result;
  }

  // Convert 'up' metric results that look like up{instance="ip:port"} = 0/1
  // to a map { ip -> port -> boolean }
  private static Map<String, Map<Integer, Boolean>> processNodeUpMetricValues(
      List<MetricQueryResponse.Entry> values) {
    Map<String, Map<Integer, Boolean>> nodePortStatus = new HashMap<>();

    values.stream()
        .filter(entry -> entry.labels != null && entry.labels.containsKey("instance"))
        .filter(entry -> CollectionUtils.isNotEmpty(entry.values))
        .forEach(
            entry -> {
              try {
                String[] hostPort = entry.labels.get("instance").split(":", 2);
                String host = hostPort[0];
                int port = Integer.parseInt(hostPort[1]);
                boolean isAlive = Util.doubleEquals(entry.values.get(0).getRight(), 1);

                nodePortStatus
                    .computeIfAbsent(host, h -> new HashMap<Integer, Boolean>())
                    .put(port, isAlive);

              } catch (Exception ex) {
                log.debug(
                    "error processing up prometheus metric entry for alive status {} : {}",
                    entry,
                    ex);
                // ignore exceptions
              }
            });

    return nodePortStatus;
  }
}
