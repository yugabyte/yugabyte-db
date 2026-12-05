// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.controllers;

import static com.yugabyte.yw.common.NodeActionType.HARD_REBOOT;

import com.google.inject.Inject;
import com.yugabyte.yw.commissioner.Commissioner;
import com.yugabyte.yw.commissioner.Common.CloudType;
import com.yugabyte.yw.commissioner.tasks.RebootNodeInUniverse;
import com.yugabyte.yw.commissioner.tasks.params.DetachedNodeTaskParams;
import com.yugabyte.yw.commissioner.tasks.params.NodeTaskParams;
import com.yugabyte.yw.common.CustomerTaskManager;
import com.yugabyte.yw.common.KubernetesManagerFactory;
import com.yugabyte.yw.common.KubernetesUtil;
import com.yugabyte.yw.common.NodeActionType;
import com.yugabyte.yw.common.PlacementInfoUtil;
import com.yugabyte.yw.common.PlatformServiceException;
import com.yugabyte.yw.common.Util;
import com.yugabyte.yw.common.YnpProviderUtil;
import com.yugabyte.yw.common.backuprestore.ybc.YbcManager;
import com.yugabyte.yw.common.config.RuntimeConfGetter;
import com.yugabyte.yw.common.helm.HelmUtils;
import com.yugabyte.yw.common.rbac.PermissionInfo.Action;
import com.yugabyte.yw.common.rbac.PermissionInfo.ResourceType;
import com.yugabyte.yw.controllers.JWTVerifier.ClientType;
import com.yugabyte.yw.controllers.handlers.NodeInstanceHandler;
import com.yugabyte.yw.forms.NodeActionFormData;
import com.yugabyte.yw.forms.NodeDetailsResp;
import com.yugabyte.yw.forms.NodeInstanceFormData;
import com.yugabyte.yw.forms.NodeInstanceFormData.NodeInstanceData;
import com.yugabyte.yw.forms.NodeInstanceStateFormData;
import com.yugabyte.yw.forms.PlatformResults;
import com.yugabyte.yw.forms.PlatformResults.YBPSuccess;
import com.yugabyte.yw.forms.PlatformResults.YBPTask;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams.Cluster;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams.ClusterType;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams.UserIntent;
import com.yugabyte.yw.models.Audit;
import com.yugabyte.yw.models.AvailabilityZone;
import com.yugabyte.yw.models.CertificateInfo;
import com.yugabyte.yw.models.Customer;
import com.yugabyte.yw.models.CustomerTask;
import com.yugabyte.yw.models.NodeAgent;
import com.yugabyte.yw.models.NodeAgent.State;
import com.yugabyte.yw.models.NodeInstance;
import com.yugabyte.yw.models.Provider;
import com.yugabyte.yw.models.Universe;
import com.yugabyte.yw.models.common.YbaApi;
import com.yugabyte.yw.models.helpers.AllowedActionsHelper;
import com.yugabyte.yw.models.helpers.CommonUtils;
import com.yugabyte.yw.models.helpers.NodeConfig.ValidationResult;
import com.yugabyte.yw.models.helpers.NodeConfigValidator;
import com.yugabyte.yw.models.helpers.NodeDetails;
import com.yugabyte.yw.rbac.annotations.AuthzPath;
import com.yugabyte.yw.rbac.annotations.PermissionAttribute;
import com.yugabyte.yw.rbac.annotations.RequiredPermissionOnResource;
import com.yugabyte.yw.rbac.annotations.Resource;
import com.yugabyte.yw.rbac.enums.SourceType;
import io.swagger.annotations.Api;
import io.swagger.annotations.ApiImplicitParam;
import io.swagger.annotations.ApiImplicitParams;
import io.swagger.annotations.ApiOperation;
import io.swagger.annotations.Authorization;
import java.util.ArrayList;
import java.util.Collections;
import java.util.HashMap;
import java.util.List;
import java.util.Map;
import java.util.Objects;
import java.util.Optional;
import java.util.UUID;
import java.util.stream.Collectors;
import javax.annotation.Nullable;
import lombok.extern.slf4j.Slf4j;
import org.apache.commons.collections4.CollectionUtils;
import org.apache.commons.lang3.StringUtils;
import org.yaml.snakeyaml.Yaml;
import play.mvc.Http;
import play.mvc.Result;
import play.mvc.Results;

@Api(
    value = "Node instances",
    authorizations = @Authorization(AbstractPlatformController.API_KEY_AUTH))
@Slf4j
public class NodeInstanceController extends AuthenticatedController {

  @Inject Commissioner commissioner;

  @Inject NodeConfigValidator nodeConfigValidator;

  @Inject RuntimeConfGetter confGetter;

  @Inject private KubernetesManagerFactory kubernetesManagerFactory;

  private NodeInstanceHandler nodeInstanceHandler;
  private YbcManager ybcManager;

  @Inject
  public NodeInstanceController(NodeInstanceHandler nodeInstanceHandler, YbcManager ybcManager) {
    this.nodeInstanceHandler = nodeInstanceHandler;
    this.ybcManager = ybcManager;
  }

  /**
   * GET endpoint for Node data
   *
   * @param customerUuid the customer UUID
   * @param nodeUuid the node UUID
   * @return JSON response with Node data
   */
  @ApiOperation(
      value = "Get a node instance",
      response = NodeInstance.class,
      nickname = "getNodeInstance")
  @AuthzPath({
    @RequiredPermissionOnResource(
        requiredPermission =
            @PermissionAttribute(resourceType = ResourceType.OTHER, action = Action.READ),
        resourceLocation = @Resource(path = Util.CUSTOMERS, sourceType = SourceType.ENDPOINT))
  })
  public Result get(UUID customerUuid, UUID nodeUuid) {
    Customer.getOrBadRequest(customerUuid);
    NodeInstance node = NodeInstance.getOrBadRequest(nodeUuid);
    return PlatformResults.withData(node);
  }

  /**
   * GET endpoint for Node data
   *
   * @param customerUUID the customer UUID
   * @param universeUUID the universe UUID
   * @param nodeName the node name
   * @return JSON response with Node data
   */
  @ApiOperation(
      value = "Get node details",
      response = NodeDetailsResp.class,
      nickname = "getNodeDetails")
  @AuthzPath({
    @RequiredPermissionOnResource(
        requiredPermission =
            @PermissionAttribute(resourceType = ResourceType.UNIVERSE, action = Action.READ),
        resourceLocation = @Resource(path = Util.UNIVERSES, sourceType = SourceType.ENDPOINT))
  })
  public Result getNodeDetails(UUID customerUUID, UUID universeUUID, String nodeName) {
    Customer customer = Customer.getOrBadRequest(customerUUID);
    Universe universe = Universe.getOrBadRequest(universeUUID, customer);
    NodeDetails detail = universe.getNode(nodeName);
    String helmValues = "";
    Provider provider = Util.getProviderForNode(detail, universe);
    if (provider.getCloudCode() == CloudType.kubernetes) {
      // For k8s universes, show the applied kubernetes overrides for the node. Prefer the live
      // helm release values; if they cannot be fetched (e.g. operator-managed universes, where
      // the helm release is not owned by YBA), fall back to the overrides persisted on the
      // UserIntent so the UI can still display them. See PLAT-20542.
      helmValues = getAZHelmValues(universe, nodeName);
      if (StringUtils.isBlank(helmValues)) {
        helmValues = getStoredKubernetesOverrides(universe, nodeName);
      }
    }
    NodeDetailsResp resp = new NodeDetailsResp(detail, universe, helmValues);
    return PlatformResults.withData(resp);
  }

  // Returns the live helm release values for the release the nodeName is present in, or an empty
  // string if they cannot be fetched (blank values or any error). The caller decides how to fall
  // back. See getStoredKubernetesOverrides and PLAT-20542.
  private String getAZHelmValues(Universe universe, String nodeName) {
    // From nodedetails, nodeName get cluster.
    // From nodedetails get AZ name/code.
    // From provider get if it is multi az.
    // Get provider, azName get AZ config.
    // Get helm release name, namespace name and call helm get values.
    try {
      NodeDetails nodeDetails = universe.getNodeOrBadRequest(nodeName);
      UUID clusterUUID = nodeDetails.placementUuid;
      Cluster cluster = universe.getCluster(clusterUUID);
      boolean isReadOnlyCluster = cluster.clusterType == ClusterType.ASYNC;
      if (nodeDetails.cloudInfo == null) {
        log.error(
            String.format("Cloudinfo for node %s is null. Nodedetails: %s", nodeName, nodeDetails));
        throw new PlatformServiceException(
            INTERNAL_SERVER_ERROR,
            String.format("Failed to get information about node %s.", nodeName));
      }
      String azName = nodeDetails.cloudInfo.az;
      Provider provider = Util.getProviderForNode(nodeDetails, cluster);
      boolean isMultiAz = PlacementInfoUtil.isMultiAZ(provider);
      // Get AZ uuid
      Map<String, String> azConfig = AvailabilityZone.getByCode(provider, azName).getConfig();
      String helmReleaseName =
          KubernetesUtil.getHelmReleaseName(
              isMultiAz,
              universe.getUniverseDetails().nodePrefix,
              universe.getName(),
              azName,
              isReadOnlyCluster,
              universe.getUniverseDetails().useNewHelmNamingStyle);
      String namespace =
          KubernetesUtil.getKubernetesNamespace(
              universe.getUniverseDetails().nodePrefix,
              azName,
              azConfig,
              universe.getUniverseDetails().useNewHelmNamingStyle,
              isReadOnlyCluster);
      return StringUtils.defaultString(
          kubernetesManagerFactory
              .getManager()
              .getOverridenHelmReleaseValues(namespace, helmReleaseName, azConfig));
    } catch (Exception e) {
      // Expected for operator-managed universes (YBA does not own the helm release). Swallow so
      // the user can still see other node details; blank return lets the caller fall back to
      // UserIntent overrides. See PLAT-20542.
      log.debug(
          "Unable to fetch live helm release values for universe: {} node: {}. Error: {}",
          universe.getUniverseUUID(),
          nodeName,
          e.getMessage());
      return "";
    }
  }

  // Returns the kubernetes overrides persisted on the UserIntent for the node's cluster. This is
  // used as a fallback when the live helm release values cannot be fetched, most notably for
  // operator-managed universes where the overrides originate from the custom resource.
  //
  // UserIntent stores two sibling YAML documents (not nested representations):
  //   - universeOverrides: one YAML string for the whole cluster
  //   - azOverrides: Map<AZ name, YAML string> - per-AZ helm overrides (each AZ may target a
  //     different k8s cluster). This is distinct from provider/region/zone OVERRIDES config.
  // For display we deep-merge the two YAML maps at their roots (AZ wins), matching
  // KubernetesUtil's provider -> universe -> AZ merge order for the universe/AZ layers.
  private String getStoredKubernetesOverrides(Universe universe, String nodeName) {
    try {
      NodeDetails nodeDetails = universe.getNode(nodeName);
      if (nodeDetails == null) {
        return "";
      }
      Cluster cluster = universe.getCluster(nodeDetails.placementUuid);
      if (cluster == null || cluster.userIntent == null) {
        return "";
      }
      UserIntent userIntent = cluster.userIntent;
      String universeOverrides = StringUtils.defaultString(userIntent.universeOverrides);
      String azOverride = "";
      if (userIntent.azOverrides != null && nodeDetails.cloudInfo != null) {
        azOverride =
            StringUtils.defaultString(userIntent.azOverrides.get(nodeDetails.cloudInfo.az));
      }
      if (StringUtils.isBlank(azOverride)) {
        return universeOverrides;
      }
      if (StringUtils.isBlank(universeOverrides)) {
        return azOverride;
      }
      // Both fields are independent YAML docs; parse and deep-merge (AZ overrides win).
      Map<String, Object> mergedOverrides = HelmUtils.convertYamlToMap(universeOverrides);
      HelmUtils.mergeYaml(mergedOverrides, HelmUtils.convertYamlToMap(azOverride));
      return new Yaml().dump(mergedOverrides);
    } catch (Exception e) {
      log.debug(
          "Failed to read stored kubernetes overrides for universe: {} node: {}. Error: {}",
          universe.getUniverseUUID(),
          nodeName,
          e.getMessage());
      return "";
    }
  }

  /**
   * GET endpoint for Node instances.
   *
   * @param customerUuid the customer UUID
   * @param nodeIp the node IP address/FQDN (optional)
   * @return JSON response with Node data
   */
  @ApiOperation(
      value = "List all node instances of a customer",
      response = NodeInstance.class,
      nickname = "List")
  @AuthzPath({
    @RequiredPermissionOnResource(
        requiredPermission =
            @PermissionAttribute(resourceType = ResourceType.OTHER, action = Action.READ),
        resourceLocation = @Resource(path = Util.CUSTOMERS, sourceType = SourceType.ENDPOINT))
  })
  public Result listByCustomer(UUID customerUuid, @Nullable String nodeIp) {
    Customer.getOrBadRequest(customerUuid);
    List<NodeInstance> instances = NodeInstance.listByCustomer(customerUuid, nodeIp);
    return PlatformResults.withData(instances);
  }

  /**
   * GET endpoint for getting all unused nodes under a zone
   *
   * @param customerUuid the customer UUID
   * @param zoneUuid the zone UUID
   * @return JSON response with list of nodes
   */
  @ApiOperation(
      value = "List all of a zone's node instances",
      response = NodeInstance.class,
      responseContainer = "List")
  @AuthzPath({
    @RequiredPermissionOnResource(
        requiredPermission =
            @PermissionAttribute(resourceType = ResourceType.OTHER, action = Action.READ),
        resourceLocation = @Resource(path = Util.CUSTOMERS, sourceType = SourceType.ENDPOINT))
  })
  public Result listByZone(UUID customerUuid, UUID zoneUuid) {
    Customer.getOrBadRequest(customerUuid);
    AvailabilityZone.getOrBadRequest(zoneUuid);

    try {
      List<NodeInstance> nodes = NodeInstance.listByZone(zoneUuid, null /* instanceTypeCode */);
      return PlatformResults.withData(nodes);
    } catch (Exception e) {
      throw new PlatformServiceException(INTERNAL_SERVER_ERROR, e.getMessage());
    }
  }

  @ApiOperation(
      value = "List all of a provider's node instances",
      response = NodeInstance.class,
      responseContainer = "List")
  @AuthzPath({
    @RequiredPermissionOnResource(
        requiredPermission =
            @PermissionAttribute(resourceType = ResourceType.OTHER, action = Action.READ),
        resourceLocation = @Resource(path = Util.CUSTOMERS, sourceType = SourceType.ENDPOINT))
  })
  public Result listByProvider(UUID customerUUID, UUID providerUUID) {
    List<NodeInstance> regionList;
    try {
      regionList = NodeInstance.listByProvider(providerUUID);
    } catch (Exception e) {
      throw new PlatformServiceException(INTERNAL_SERVER_ERROR, e.getMessage());
    }
    return PlatformResults.withData(regionList);
  }

  // The zone UUID comes from the path, so check that it belongs to the customer in the path.
  private static AvailabilityZone getZoneOrBadRequest(UUID customerUuid, UUID zoneUuid) {
    AvailabilityZone az = AvailabilityZone.getOrBadRequest(zoneUuid);
    if (!customerUuid.equals(az.getProvider().getCustomerUUID())) {
      throw new PlatformServiceException(BAD_REQUEST, "Invalid AvailabilityZone UUID: " + zoneUuid);
    }
    return az;
  }

  // A request with a node agent token may only add or validate the agent's own node.
  private void checkNodeAgentOwnsNodeIps(UUID customerUuid, List<String> nodeIps) {
    Optional<ClientType> clientTypeOp = maybeGetJWTClientType();
    if (clientTypeOp.isEmpty() || clientTypeOp.get() != ClientType.NODE_AGENT) {
      return;
    }
    NodeAgent nodeAgent = NodeAgent.getOrBadRequest(customerUuid, getJWTClientUuid());
    if (nodeIps.stream().anyMatch(ip -> !Objects.equals(ip, nodeAgent.getIp()))) {
      log.warn("Node agent {} sent a node IP other than its own", nodeAgent.getUuid());
      throw new PlatformServiceException(FORBIDDEN, "Forbidden");
    }
  }

  /**
   * Validates the node instance.
   *
   * @param customerUuid the customer UUID
   * @param zoneUuid the zone UUID
   * @return YBSuccess or throws PlatformServiceException with bad request code.
   */
  @ApiOperation(
      value = "Validate a node instance",
      response = ValidationResult.class,
      responseContainer = "Map",
      nickname = "validateNodeInstance")
  @ApiImplicitParam(
      name = "Node instance",
      value = "Node instance data to be validated",
      required = true,
      dataType = "com.yugabyte.yw.forms.NodeInstanceFormData.NodeInstanceData",
      paramType = "body")
  @AuthzPath({
    @RequiredPermissionOnResource(
        requiredPermission =
            @PermissionAttribute(resourceType = ResourceType.OTHER, action = Action.UPDATE),
        resourceLocation = @Resource(path = Util.CUSTOMERS, sourceType = SourceType.ENDPOINT))
  })
  public Result validate(UUID customerUuid, UUID zoneUuid, Http.Request request) {
    NodeInstanceData nodeData = parseJsonAndValidate(request, NodeInstanceData.class);
    Customer.getOrBadRequest(customerUuid);
    AvailabilityZone az = getZoneOrBadRequest(customerUuid, zoneUuid);
    checkNodeAgentOwnsNodeIps(customerUuid, Collections.singletonList(nodeData.ip));
    return PlatformResults.withData(
        nodeConfigValidator.validateNodeConfigs(az.getProvider(), nodeData, true));
  }

  /**
   * POST endpoint for creating new Node(s)
   *
   * @param customerUuid the customer UUID
   * @param zoneUuid the zone UUID
   * @return JSON response of newly created Nodes
   */
  @ApiOperation(
      value = "Create a node instance",
      response = NodeInstance.class,
      responseContainer = "Map",
      nickname = "createNodeInstance")
  @ApiImplicitParams({
    @ApiImplicitParam(
        name = "Node instance",
        value = "Node instance data to be created",
        required = true,
        dataType = "com.yugabyte.yw.forms.NodeInstanceFormData",
        paramType = "body")
  })
  @AuthzPath({
    @RequiredPermissionOnResource(
        requiredPermission =
            @PermissionAttribute(resourceType = ResourceType.OTHER, action = Action.CREATE),
        resourceLocation = @Resource(path = Util.CUSTOMERS, sourceType = SourceType.ENDPOINT))
  })
  public Result create(UUID customerUuid, UUID zoneUuid, Http.Request request) {
    Customer.getOrBadRequest(customerUuid);
    AvailabilityZone az = getZoneOrBadRequest(customerUuid, zoneUuid);
    NodeInstanceFormData nodeInstanceFormData =
        parseJsonAndValidate(request, NodeInstanceFormData.class);
    List<NodeInstanceData> nodeDataList = nodeInstanceFormData.nodes;
    checkNodeAgentOwnsNodeIps(
        customerUuid, nodeDataList.stream().map(n -> n.ip).collect(Collectors.toList()));
    Optional<ClientType> clientTypeOp = maybeGetJWTClientType();
    List<String> createdNodeUuids = new ArrayList<>(nodeDataList.size());
    Provider provider = az.getProvider();
    YnpProviderUtil.checkYnpManagedProvider(
        confGetter, provider, request, "Adding a node instance");
    Map<String, NodeInstance> nodes = new HashMap<>();
    for (NodeInstanceData nodeData : nodeDataList) {
      if (!NodeInstance.checkIpInUse(nodeData.ip)) {
        if (clientTypeOp.isPresent() && clientTypeOp.get() == ClientType.NODE_AGENT) {
          NodeAgent nodeAgent = NodeAgent.getOrBadRequest(customerUuid, getJWTClientUuid());
          nodeAgent.ensureState(State.READY);
          List<ValidationResult> failedResults =
              nodeConfigValidator.validateNodeConfigs(provider, nodeData, true).values().stream()
                  .filter(r -> r.isRequired())
                  .filter(r -> !r.isValid())
                  .collect(Collectors.toList());
          if (CollectionUtils.isNotEmpty(failedResults)) {
            log.error("Failed node configuration types: {}", failedResults);
            throw new PlatformServiceException(
                BAD_REQUEST, "Invalid node configurations: " + failedResults);
          }
        }
        NodeInstance node = NodeInstance.create(zoneUuid, nodeData);
        nodes.put(node.getDetails().ip, node);
        createdNodeUuids.add(node.getNodeUuid().toString());
      }
    }
    if (nodes.size() > 0) {
      auditService()
          .createAuditEntryWithReqBody(
              request,
              Audit.TargetType.NodeInstance,
              createdNodeUuids.toString(),
              Audit.ActionType.Create);
      return PlatformResults.withData(nodes);
    }
    throw new PlatformServiceException(
        BAD_REQUEST, "Invalid nodes in request. Duplicate IP Addresses are not allowed.");
  }

  @ApiOperation(value = "Detached node action", response = YBPTask.class)
  @ApiImplicitParams({
    @ApiImplicitParam(
        name = "Node action",
        value = "Node action data to be updated",
        required = true,
        dataType = "com.yugabyte.yw.forms.NodeActionFormData",
        paramType = "body")
  })
  @AuthzPath({
    @RequiredPermissionOnResource(
        requiredPermission =
            @PermissionAttribute(resourceType = ResourceType.OTHER, action = Action.UPDATE),
        resourceLocation = @Resource(path = Util.CUSTOMERS, sourceType = SourceType.ENDPOINT))
  })
  public Result detachedNodeAction(
      UUID customerUUID, UUID providerUUID, String instanceIP, Http.Request request) {
    // Validate customer UUID and universe UUID and AWS provider.
    Customer customer = Customer.getOrBadRequest(customerUUID);
    Provider provider = Provider.getOrBadRequest(providerUUID);
    NodeInstance node = findNodeOrThrow(provider, instanceIP);
    NodeActionFormData nodeActionFormData = parseJsonAndValidate(request, NodeActionFormData.class);
    NodeActionType nodeAction = nodeActionFormData.getNodeAction();
    if (!nodeAction.isForDetached()) {
      throw new PlatformServiceException(
          BAD_REQUEST, "Should provide only detached node action, but found " + nodeAction);
    }
    if (nodeAction == NodeActionType.PRECHECK_DETACHED
        && node.getState().equals(NodeInstance.State.USED)) {
      return Results.status(OK); // Skip checks for node in use
    }
    List<CustomerTask> running = CustomerTask.findIncompleteByTargetUUID(node.getNodeUuid());
    if (!running.isEmpty()) {
      throw new PlatformServiceException(
          CONFLICT, "Node " + node.getNodeUuid() + " has incomplete tasks");
    }
    DetachedNodeTaskParams taskParams = new DetachedNodeTaskParams();
    taskParams.setNodeUuid(node.getNodeUuid());
    taskParams.setInstanceType(node.getInstanceTypeCode());
    taskParams.setAzUuid(node.getZoneUuid());

    UUID taskUUID = commissioner.submit(nodeAction.getCommissionerTask(), taskParams);
    CustomerTask.create(
        customer,
        node.getNodeUuid(),
        taskUUID,
        CustomerTask.TargetType.Node,
        nodeAction.getCustomerTask(),
        node.getNodeName());

    auditService()
        .createAuditEntryWithReqBody(
            request,
            Audit.TargetType.NodeInstance,
            Objects.toString(node.getNodeUuid(), null),
            Audit.ActionType.Create,
            taskUUID);
    return new YBPTask(taskUUID).asResult();
  }

  @ApiOperation(value = "Delete a node instance", response = YBPSuccess.class)
  @AuthzPath({
    @RequiredPermissionOnResource(
        requiredPermission =
            @PermissionAttribute(resourceType = ResourceType.OTHER, action = Action.DELETE),
        resourceLocation = @Resource(path = Util.CUSTOMERS, sourceType = SourceType.ENDPOINT))
  })
  public Result deleteInstance(
      UUID customerUUID, UUID providerUUID, String instanceIP, Http.Request request) {
    Customer.getOrBadRequest(customerUUID);
    Provider provider = Provider.getOrBadRequest(providerUUID);
    // The provider UUID comes from the path, so check that it belongs to the customer in the path.
    if (!customerUUID.equals(provider.getCustomerUUID())) {
      throw new PlatformServiceException(BAD_REQUEST, "Cannot find provider " + providerUUID);
    }
    NodeInstance nodeToBeFound = findNodeOrThrow(provider, instanceIP);
    if (nodeToBeFound.isUsed()) {
      throw new PlatformServiceException(BAD_REQUEST, "Node is in use");
    }
    nodeInstanceHandler.deleteInstance(provider, nodeToBeFound);
    auditService()
        .createAuditEntry(
            request,
            Audit.TargetType.NodeInstance,
            Objects.toString(nodeToBeFound.getNodeUuid(), null),
            Audit.ActionType.Delete);
    return YBPSuccess.empty();
  }

  @ApiOperation(
      value = "Perform the specified action on the universe node",
      response = YBPTask.class)
  @ApiImplicitParams({
    @ApiImplicitParam(
        name = "Node action",
        value = "Details of the node action to be performed",
        required = true,
        dataType = "com.yugabyte.yw.forms.NodeActionFormData",
        paramType = "body")
  })
  @AuthzPath({
    @RequiredPermissionOnResource(
        requiredPermission =
            @PermissionAttribute(resourceType = ResourceType.UNIVERSE, action = Action.UPDATE),
        resourceLocation = @Resource(path = Util.UNIVERSES, sourceType = SourceType.ENDPOINT))
  })
  public Result nodeAction(
      UUID customerUUID, UUID universeUUID, String nodeName, Http.Request request) {
    Customer customer = Customer.getOrBadRequest(customerUUID);
    Universe universe = Universe.getOrBadRequest(universeUUID, customer);
    universe.getNodeOrBadRequest(nodeName);
    NodeActionFormData nodeActionFormData = parseJsonAndValidate(request, NodeActionFormData.class);

    if (!universe.getUniverseDetails().isUniverseEditable()) {
      String errMsg = "Node actions cannot be performed on universe UUID " + universeUUID;
      log.error(errMsg);
      throw new PlatformServiceException(BAD_REQUEST, errMsg);
    }

    NodeActionType nodeAction = nodeActionFormData.getNodeAction();
    boolean force = nodeActionFormData.isForce();
    NodeTaskParams taskParams = new NodeTaskParams();

    if (nodeAction == NodeActionType.REBOOT || nodeAction == HARD_REBOOT) {
      RebootNodeInUniverse.Params params =
          UniverseControllerRequestBinder.deepCopy(
              universe.getUniverseDetails(), RebootNodeInUniverse.Params.class);
      params.isHardReboot = nodeAction == HARD_REBOOT;
      params.skipWaitingForMasterLeader = force;
      taskParams = params;
    } else {
      taskParams =
          UniverseControllerRequestBinder.deepCopy(
              universe.getUniverseDetails(), NodeTaskParams.class);
    }

    taskParams.nodeName = nodeName;
    taskParams.creatingUser = CommonUtils.getUserFromContext();
    if (universe.isYbcEnabled()) {
      taskParams.setYbcSoftwareVersion(ybcManager.getStableYbcVersion());
    }
    taskParams.runOnlyPrechecks = nodeActionFormData.isRunOnlyPrechecks();

    // Check deleting/removing a node will not go below the RF
    if (!force) {
      new AllowedActionsHelper(universe, universe.getNode(nodeName))
          .allowedOrBadRequest(nodeAction);
    }
    if (nodeAction == NodeActionType.ADD
        || nodeAction == NodeActionType.START
        || nodeAction == NodeActionType.START_MASTER
        || nodeAction == NodeActionType.STOP
        || nodeAction == NodeActionType.REPLACE) {
      if (!CertificateInfo.isCertificateValid(taskParams.rootCA)) {
        String errMsg =
            String.format(
                "The certificate %s needs info. Update the cert and retry.",
                CertificateInfo.get(taskParams.rootCA).getLabel());
        log.error(errMsg);
        throw new PlatformServiceException(BAD_REQUEST, errMsg);
      }
    }

    if (nodeAction == NodeActionType.QUERY) {
      String errMsg = "Node action not allowed for this action type.";
      log.error(errMsg);
      throw new PlatformServiceException(BAD_REQUEST, errMsg);
    }

    log.info(
        "{} Node {} in universe={}: name={} at version={}.",
        nodeAction.toString(false),
        nodeName,
        universe.getUniverseUUID(),
        universe.getName(),
        universe.getVersion());

    UUID taskUUID = commissioner.submit(nodeAction.getCommissionerTask(), taskParams);
    CustomerTask.create(
        customer,
        universe.getUniverseUUID(),
        taskUUID,
        CustomerTask.TargetType.Node,
        nodeAction.getCustomerTask(),
        nodeName,
        CustomerTaskManager.getCustomTaskName(nodeAction.getCustomerTask(), taskParams, null));
    log.info(
        "Saved task uuid {} in customer tasks table for universe {} : {} for node {}",
        taskUUID,
        universe.getUniverseUUID(),
        universe.getName(),
        nodeName);
    auditService()
        .createAuditEntryWithReqBody(
            request, Audit.TargetType.NodeInstance, nodeName, Audit.ActionType.Update, taskUUID);
    return new YBPTask(taskUUID).asResult();
  }

  @ApiOperation(
      notes = "WARNING: This is a preview API that could change.",
      value = "Update node instance state",
      response = YBPTask.class)
  @ApiImplicitParams({
    @ApiImplicitParam(
        name = "NodeInstanceStateFormData",
        value = "Resultant node instance state to transition to",
        required = true,
        dataType = "com.yugabyte.yw.forms.NodeInstanceStateFormData",
        paramType = "body")
  })
  @AuthzPath({
    @RequiredPermissionOnResource(
        requiredPermission =
            @PermissionAttribute(resourceType = ResourceType.OTHER, action = Action.UPDATE),
        resourceLocation = @Resource(path = Util.CUSTOMERS, sourceType = SourceType.ENDPOINT))
  })
  @YbaApi(visibility = YbaApi.YbaApiVisibility.PREVIEW, sinceYBAVersion = "2024.1.0.0")
  public Result updateState(
      UUID customerUUID, UUID providerUUID, String instanceIP, Http.Request request) {
    Customer c = Customer.getOrBadRequest(customerUUID);
    Provider provider = Provider.getOrBadRequest(customerUUID, providerUUID);
    NodeInstance node = findNodeOrThrow(provider, instanceIP);
    NodeInstanceStateFormData payload =
        parseJsonAndValidate(request, NodeInstanceStateFormData.class);

    List<CustomerTask> running = CustomerTask.findIncompleteByTargetUUID(node.getNodeUuid());
    if (!running.isEmpty()) {
      throw new PlatformServiceException(
          CONFLICT, "Node " + node.getNodeUuid() + " has incomplete tasks");
    }
    UUID taskUUID = nodeInstanceHandler.updateState(payload, node, provider, c);

    auditService()
        .createAuditEntryWithReqBody(
            request,
            Audit.TargetType.NodeInstance,
            Objects.toString(node.getNodeUuid(), null),
            Audit.ActionType.Update,
            taskUUID);

    return new YBPTask(taskUUID).asResult();
  }

  private NodeInstance findNodeOrThrow(Provider provider, String instanceIP) {
    List<NodeInstance> nodesInProvider = NodeInstance.listByProvider(provider.getUuid());
    // TODO: Need to convert routes to use UUID instead of instances' IP address
    // See: https://github.com/yugabyte/yugabyte-db/issues/7936
    return nodesInProvider.stream()
        .filter(node -> node.getDetails().ip.equals(instanceIP))
        .findFirst()
        .orElseThrow(() -> new PlatformServiceException(BAD_REQUEST, "Node Not Found"));
  }
}
