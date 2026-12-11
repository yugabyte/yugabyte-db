// Copyright (c) YugabyteDB, Inc.

package api.v2.handlers;

import static api.v2.handlers.HandlerPagingSupport.normalize;
import static play.mvc.Http.Status.BAD_REQUEST;
import static play.mvc.Http.Status.CONFLICT;
import static play.mvc.Http.Status.INTERNAL_SERVER_ERROR;
import static play.mvc.Http.Status.METHOD_NOT_ALLOWED;

import api.v2.mappers.ClusterMapper;
import api.v2.mappers.UniverseDefinitionTaskParamsMapper;
import api.v2.mappers.UniverseResourceDetailsMapper;
import api.v2.mappers.UniverseRespMapper;
import api.v2.mappers.UserIntentMapper;
import api.v2.models.AttachUniverseSpec;
import api.v2.models.CheckResizeOptionsResp;
import api.v2.models.CheckResizeOptionsSpec;
import api.v2.models.ClusterAddSpec;
import api.v2.models.ClusterEditSpec;
import api.v2.models.ClusterNodeSpec;
import api.v2.models.ClusterPerProviderSpec;
import api.v2.models.ClusterProviderEditSpec;
import api.v2.models.ClusterProviderSpec;
import api.v2.models.ClusterSpec;
import api.v2.models.ClusterSpec.ClusterTypeEnum;
import api.v2.models.CollectFilesRequest;
import api.v2.models.CollectFilesResponse;
import api.v2.models.CollectedFileResult;
import api.v2.models.DetachUniverseSpec;
import api.v2.models.ExecutionSummary;
import api.v2.models.FileCollectionOptions;
import api.v2.models.FileCollectionSummary;
import api.v2.models.NodeFileCollectionResult;
import api.v2.models.NodeScriptResult;
import api.v2.models.NodeSelection;
import api.v2.models.ResizeUpdateOption;
import api.v2.models.RunScriptRequest;
import api.v2.models.RunScriptResponse;
import api.v2.models.ScriptOptions;
import api.v2.models.UniverseCreateSpec;
import api.v2.models.UniverseCrossCloudFederationSpec;
import api.v2.models.UniverseDeleteSpec;
import api.v2.models.UniverseEditSpec;
import api.v2.models.UniverseOperatorImportReq;
import api.v2.models.UniversePagedQuerySpec;
import api.v2.models.UniversePagedResp;
import api.v2.models.UniverseSpec;
import api.v2.models.UniverseValidateKubernetesOverrides;
import api.v2.models.YBATask;
import api.v2.models.YBAValidationResponse;
import api.v2.utils.ApiControllerUtils;
import api.v2.utils.NormalizedPaginationSpec;
import com.fasterxml.jackson.core.JsonProcessingException;
import com.fasterxml.jackson.databind.JsonNode;
import com.google.inject.Inject;
import com.yugabyte.yw.cloud.UniverseResourceDetails;
import com.yugabyte.yw.commissioner.Commissioner;
import com.yugabyte.yw.commissioner.Common;
import com.yugabyte.yw.commissioner.tasks.ManageCrossCloudFederationUniverse;
import com.yugabyte.yw.commissioner.tasks.OperatorImportUniverse;
import com.yugabyte.yw.commissioner.tasks.UniverseTaskBase.ServerType;
import com.yugabyte.yw.common.AppConfigHelper;
import com.yugabyte.yw.common.ConfigHelper;
import com.yugabyte.yw.common.CustomerTaskManager;
import com.yugabyte.yw.common.FileCollectionDownloader;
import com.yugabyte.yw.common.KubernetesUtil;
import com.yugabyte.yw.common.LocalhostAccessChecker;
import com.yugabyte.yw.common.NodeFileCollector;
import com.yugabyte.yw.common.NodeScriptRunner;
import com.yugabyte.yw.common.PlacementInfoUtil;
import com.yugabyte.yw.common.PlatformServiceException;
import com.yugabyte.yw.common.RedactingService;
import com.yugabyte.yw.common.ReleaseContainer;
import com.yugabyte.yw.common.ReleaseManager;
import com.yugabyte.yw.common.SwamperHelper;
import com.yugabyte.yw.common.Util;
import com.yugabyte.yw.common.YsqlQueryExecutor;
import com.yugabyte.yw.common.audit.AuditService;
import com.yugabyte.yw.common.config.GlobalConfKeys;
import com.yugabyte.yw.common.config.ProviderConfKeys;
import com.yugabyte.yw.common.config.RuntimeConfGetter;
import com.yugabyte.yw.common.config.UniverseConfKeys;
import com.yugabyte.yw.common.gflags.GFlagsUtil;
import com.yugabyte.yw.common.gflags.GFlagsValidation;
import com.yugabyte.yw.common.kms.util.EncryptionAtRestUtil;
import com.yugabyte.yw.common.metrics.MetricService;
import com.yugabyte.yw.common.operator.utils.KubernetesEnvironmentVariables;
import com.yugabyte.yw.common.operator.utils.OperatorUtils;
import com.yugabyte.yw.common.operator.utils.UniverseImporter;
import com.yugabyte.yw.common.rbac.PermissionInfo.Action;
import com.yugabyte.yw.common.rbac.PermissionInfo.ResourceType;
import com.yugabyte.yw.common.rbac.RoleBindingUtil;
import com.yugabyte.yw.controllers.handlers.KubernetesOverridesHandler;
import com.yugabyte.yw.controllers.handlers.UniverseCRUDHandler;
import com.yugabyte.yw.controllers.handlers.UniverseInfoHandler;
import com.yugabyte.yw.forms.RunQueryFormData;
import com.yugabyte.yw.forms.UniverseConfigureTaskParams;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams.Cluster;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams.ClusterType;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams.ProviderSpecification;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams.UserIntent;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams.UserIntentOverrides;
import com.yugabyte.yw.forms.UniverseResp;
import com.yugabyte.yw.models.AttachDetachSpec;
import com.yugabyte.yw.models.AttachDetachSpec.PlatformPaths;
import com.yugabyte.yw.models.Audit;
import com.yugabyte.yw.models.Backup;
import com.yugabyte.yw.models.CertificateInfo;
import com.yugabyte.yw.models.Customer;
import com.yugabyte.yw.models.CustomerTask;
import com.yugabyte.yw.models.ImageBundle;
import com.yugabyte.yw.models.InstanceType;
import com.yugabyte.yw.models.KmsConfig;
import com.yugabyte.yw.models.KmsHistory;
import com.yugabyte.yw.models.NodeInstance;
import com.yugabyte.yw.models.PriceComponent;
import com.yugabyte.yw.models.Provider;
import com.yugabyte.yw.models.Schedule;
import com.yugabyte.yw.models.Universe;
import com.yugabyte.yw.models.Universe.UniverseUpdater;
import com.yugabyte.yw.models.Users;
import com.yugabyte.yw.models.XClusterConfig;
import com.yugabyte.yw.models.YugawareProperty;
import com.yugabyte.yw.models.configs.CustomerConfig;
import com.yugabyte.yw.models.helpers.CloudInfoInterface;
import com.yugabyte.yw.models.helpers.CommonUtils;
import com.yugabyte.yw.models.helpers.CrossCloudFederationTarget;
import com.yugabyte.yw.models.helpers.NodeDetails;
import com.yugabyte.yw.models.helpers.PlacementInfo;
import com.yugabyte.yw.models.helpers.TaskType;
import com.yugabyte.yw.models.helpers.provider.KubernetesInfo;
import io.ebean.PagedList;
import io.ebean.annotation.Transactional;
import java.io.File;
import java.io.IOException;
import java.io.InputStream;
import java.nio.file.Files;
import java.util.ArrayList;
import java.util.Collection;
import java.util.Collections;
import java.util.HashMap;
import java.util.LinkedHashMap;
import java.util.LinkedHashSet;
import java.util.List;
import java.util.Map;
import java.util.Objects;
import java.util.Set;
import java.util.UUID;
import java.util.function.Predicate;
import java.util.stream.Collectors;
import javax.annotation.Nullable;
import javax.validation.Valid;
import lombok.extern.slf4j.Slf4j;
import org.apache.commons.collections4.CollectionUtils;
import org.apache.commons.collections4.MapUtils;
import org.apache.commons.lang3.StringUtils;
import play.libs.Json;
import play.mvc.Http.Request;

@Slf4j
public class UniverseManagementHandler extends ApiControllerUtils {
  private static final String UNSUPPORTED_PROVIDER_SPECS_ERROR =
      "provider_specs is not supported for provider type ";
  // A read replica is on provider specifications exactly when its primary cluster is.
  private static final String RR_PROVIDER_SPECS_ERROR =
      "provider_specs can be set on a read replica only when the primary cluster uses"
          + " provider_specs";
  private static final String EDIT_PROVIDER_SPECS_MIX_ERROR =
      "The primary cluster and its read replicas must all use provider_specs or none of them;"
          + " list every cluster that doesn't use them yet with provider_specs";

  private final RuntimeConfGetter confGetter;
  private final ReleaseManager releaseManager;
  private final SwamperHelper swamperHelper;
  private final ConfigHelper configHelper;
  private final UniverseCRUDHandler universeCRUDHandler;
  private final UniverseInfoHandler universeInfoHandler;
  private final Commissioner commissioner;
  private final YsqlQueryExecutor ysqlQueryExecutor;
  private final NodeScriptRunner nodeScriptRunner;
  private final NodeFileCollector nodeFileCollector;
  private final FileCollectionDownloader fileCollectionDownloader;
  private final LocalhostAccessChecker localhostChecker;
  private final RoleBindingUtil roleBindingUtil;
  private final KubernetesOverridesHandler kubernetesOverridesHandler;
  private final MetricService metricService;
  private final GFlagsValidation gFlagsValidation;

  @Inject
  public UniverseManagementHandler(
      AuditService auditService,
      RuntimeConfGetter confGetter,
      ReleaseManager releaseManager,
      SwamperHelper swamperHelper,
      ConfigHelper configHelper,
      UniverseCRUDHandler universeCRUDHandler,
      UniverseInfoHandler universeInfoHandler,
      Commissioner commissioner,
      YsqlQueryExecutor ysqlQueryExecutor,
      NodeScriptRunner nodeScriptRunner,
      NodeFileCollector nodeFileCollector,
      FileCollectionDownloader fileCollectionDownloader,
      LocalhostAccessChecker localhostChecker,
      RoleBindingUtil roleBindingUtil,
      KubernetesOverridesHandler kubernetesOverridesHandler,
      MetricService metricService,
      GFlagsValidation gFlagsValidation) {
    super(auditService);
    this.metricService = metricService;
    this.gFlagsValidation = gFlagsValidation;
    this.confGetter = confGetter;
    this.releaseManager = releaseManager;
    this.swamperHelper = swamperHelper;
    this.configHelper = configHelper;
    this.universeCRUDHandler = universeCRUDHandler;
    this.universeInfoHandler = universeInfoHandler;
    this.commissioner = commissioner;
    this.ysqlQueryExecutor = ysqlQueryExecutor;
    this.nodeScriptRunner = nodeScriptRunner;
    this.nodeFileCollector = nodeFileCollector;
    this.fileCollectionDownloader = fileCollectionDownloader;
    this.localhostChecker = localhostChecker;
    this.roleBindingUtil = roleBindingUtil;
    this.kubernetesOverridesHandler = kubernetesOverridesHandler;
  }

  private static final String RELEASES_PATH = "yb.releases.path";

  /** Default max script file size for audit logging (1 MB) */
  private static final long DEFAULT_MAX_SCRIPT_FILE_SIZE_BYTES = 1024 * 1024;

  private static final int DEFAULT_MAX_PARALLEL_NODES = 50;

  public api.v2.models.Universe getUniverse(UUID cUUID, UUID uniUUID)
      throws JsonProcessingException {
    Customer customer = Customer.getOrNotFound(cUUID);
    Universe universe = Universe.getOrBadRequest(uniUUID, customer);
    // When new UI is turned on, initializing single partition if needed.
    if (isNewUI()) {
      boolean oldGeoPartitioned = isOldGeoPartitioned(universe.getUniverseDetails());
      for (Cluster cluster : universe.getUniverseDetails().clusters) {
        // Converting an old geo-partitioned primary to a single partition needs the runtime
        // config, so it is never done implicitly. Read replicas can always be converted.
        if (oldGeoPartitioned && cluster.clusterType == ClusterType.PRIMARY) {
          log.debug(
              "Universe {} is old geo-partitioned, cannot convert primary cluster automatically",
              universe.getUniverseUUID());
          continue;
        }
        initPartitions(cluster);
      }
    }
    // get v1 Universe
    com.yugabyte.yw.forms.UniverseResp v1Response =
        com.yugabyte.yw.forms.UniverseResp.create(universe, null, confGetter);
    log.info("Getting Universe with UUID: {}", uniUUID);
    api.v2.models.Universe v2Response =
        UniverseRespMapper.INSTANCE.toV2Universe(v1Response, universe);
    setXClusterConfigUuids(
        v2Response,
        uniUUID,
        XClusterConfig.findConfigUuidsByUniverseUuids(Collections.singleton(uniUUID)));
    if (log.isTraceEnabled()) {
      log.trace("Got Universe {}", prettyPrint(v2Response));
    }
    return v2Response;
  }

  public UniversePagedResp pageListUniverses(UUID cUUID, UniversePagedQuerySpec spec)
      throws Exception {
    Users user = CommonUtils.getUserFromContext();
    NormalizedPaginationSpec normalized = normalize(spec);

    Set<UUID> resourceUUIDs =
        roleBindingUtil.getResourceUuids(user.getUuid(), ResourceType.UNIVERSE, Action.READ);

    if (resourceUUIDs.isEmpty()) {
      UniversePagedResp resp = new UniversePagedResp().setEntities(new ArrayList<>());
      resp.setTotalCount(0).setHasNext(false).setHasPrev(false);
      return resp;
    }

    String nameFilter =
        spec.getFilter() != null ? StringUtils.trimToNull(spec.getFilter().getName()) : null;

    Customer customer = Customer.getOrNotFound(cUUID);
    var expr =
        CommonUtils.appendInClause(
            Universe.find.query().where().eq("customer_id", customer.getId()),
            "universeUUID",
            resourceUUIDs);
    if (nameFilter != null) {
      expr = expr.eq("name", nameFilter);
    }

    String order = normalized.order();
    // sort: case-insensitive name, then UUID; null names sort like empty.
    String orderBy = String.format("coalesce(lower(name), '') %s, universe_uuid %s", order, order);

    PagedList<Universe> pagedList = HandlerPagingSupport.getPagedList(expr, normalized, orderBy);
    Universe.loadUniverseDetails(pagedList.getList());
    List<UniverseResp> page = UniverseResp.create(customer, pagedList.getList(), confGetter);

    List<UUID> universeUuids = new ArrayList<>(pagedList.getList().size());
    for (Universe u : pagedList.getList()) {
      universeUuids.add(u.getUniverseUUID());
    }
    XClusterConfig.ConfigUuidsByUniverse configUuids =
        XClusterConfig.findConfigUuidsByUniverseUuids(universeUuids);
    List<api.v2.models.Universe> v2Universes = new ArrayList<>(page.size());
    for (int i = 0; i < page.size(); i++) {
      UniverseResp r = page.get(i);
      Universe u = pagedList.getList().get(i);
      api.v2.models.Universe v2Universe = UniverseRespMapper.INSTANCE.toV2Universe(r, u);
      setXClusterConfigUuids(v2Universe, u.getUniverseUUID(), configUuids);
      v2Universes.add(v2Universe);
    }

    return new UniversePagedResp(pagedList).setEntities(v2Universes);
  }

  private static void setXClusterConfigUuids(
      api.v2.models.Universe v2Universe,
      UUID universeUuid,
      XClusterConfig.ConfigUuidsByUniverse configUuids) {
    if (v2Universe.getInfo() == null || v2Universe.getInfo().getxClusterInfo() == null) {
      return;
    }
    v2Universe
        .getInfo()
        .getxClusterInfo()
        .sourceXClusterConfigs(new ArrayList<>(configUuids.sourceConfigUuids(universeUuid)))
        .targetXClusterConfigs(new ArrayList<>(configUuids.targetConfigUuids(universeUuid)));
  }

  public YBATask createUniverse(Request request, UUID cUUID, UniverseCreateSpec universeSpec) {
    Customer customer = Customer.getOrNotFound(cUUID);
    log.info("Create Universe with v2 spec: {}", prettyPrint(universeSpec));
    checkCreateSpecProviders(cUUID, universeSpec);
    // map universeSpec to v1 universe details
    UniverseDefinitionTaskParams v1DefnParams =
        UniverseDefinitionTaskParamsMapper.INSTANCE.toV1UniverseDefinitionTaskParamsFromCreateSpec(
            universeSpec);
    checkKubernetesReadReplicas(
        v1DefnParams.getPrimaryCluster(), v1DefnParams.getReadOnlyClusters());
    v1DefnParams.clusters.forEach(this::fillAndVerifyK8sResourceSpecs);
    UniverseConfigureTaskParams v1Params =
        UniverseDefinitionTaskParamsMapper.INSTANCE.toUniverseConfigureTaskParams(
            v1DefnParams, request);
    // As in V1, a single-provider cluster is stored as a provider specification.
    Util.convertOldSchemaToProviderSpecificationsForV2(confGetter, v1Params);
    log.debug("Create Universe translated to v1 spec: {}", prettyPrint(v1Params));
    // create universe with v1 spec
    v1Params.clusterOperation = UniverseConfigureTaskParams.ClusterOperationType.CREATE;
    v1Params.currentClusterType = ClusterType.PRIMARY;
    boolean primaryUsesPartitions = usePartitionsPath(ClusterType.PRIMARY, v1Params);
    v1Params.newUI = primaryUsesPartitions;
    if (primaryUsesPartitions) {
      dropDefaultRegion(v1Params, ClusterType.PRIMARY);
    }

    universeCRUDHandler.configure(customer, v1Params);

    if (v1Params.clusters.stream().anyMatch(cluster -> cluster.clusterType == ClusterType.ASYNC)) {
      v1Params.currentClusterType = ClusterType.ASYNC;
      prepareReadReplicas(v1Params, primaryUsesPartitions);

      universeCRUDHandler.configure(customer, v1Params);
      v1Params.newUI = primaryUsesPartitions;
    }
    com.yugabyte.yw.forms.UniverseResp universeResp =
        universeCRUDHandler.createUniverse(customer, v1Params);
    return new YBATask().resourceUuid(universeResp.universeUUID).taskUuid(universeResp.taskUUID);
  }

  public YBATask editUniverse(
      Request request, UUID cUUID, UUID uniUUID, UniverseEditSpec universeEditSpec) {
    Customer customer = Customer.getOrNotFound(cUUID);
    Universe dbUniverse = Universe.getOrBadRequest(uniUUID, customer);
    JsonNode dbUniverseDetailsJson = Json.toJson(dbUniverse.getUniverseDetails());
    // Must be captured here, before the edit spec is mapped below: that mapping uses
    // dbUniverse.getUniverseDetails() as its @MappingTarget, i.e. it overwrites the in-memory
    // persisted placement with the requested one. Anything read from dbUniverse after that point
    // reflects the request, not what is deployed.
    Map<UUID, Map<UUID, K8sStsIndices>> savedK8sStsIndices = captureK8sStsIndices(dbUniverse);
    Map<UUID, String> savedInstanceTypes = new HashMap<>();
    if (Util.isKubernetesBasedUniverse(dbUniverse)) {
      for (Cluster cluster : dbUniverse.getUniverseDetails().clusters) {
        UUID providerUUID = Util.getSingleProviderUUID(cluster);
        savedInstanceTypes.put(cluster.uuid, cluster.userIntent.getBaseInstanceType(providerUUID));
      }
    }
    boolean oldGeoPartitioned = isOldGeoPartitioned(dbUniverse.getUniverseDetails());
    UniverseCRUDHandler.checkInstanceTypeConsistency(dbUniverse);
    log.info("Edit Universe with v2 spec: {}", prettyPrint(universeEditSpec));
    markProviderSpecsClustersWithoutConversion(dbUniverse.getUniverseDetails());
    if (universeEditSpec.getClusters() != null) {
      Set<UUID> convertedClusters =
          universeEditSpec.getClusters().stream()
              .filter(c -> !CollectionUtils.isEmpty(c.getProviderSpecs()))
              .map(ClusterEditSpec::getUuid)
              .collect(Collectors.toSet());
      for (ClusterEditSpec clusterEditSpec : universeEditSpec.getClusters()) {
        Cluster storedCluster =
            dbUniverse.getUniverseDetails().getClusterByUuid(clusterEditSpec.getUuid());
        validateProviderSpecs(cUUID, clusterEditSpec.getProviderSpecs(), storedCluster);
        boolean usesProviderSpecs =
            !CollectionUtils.isEmpty(clusterEditSpec.getProviderSpecs())
                || (storedCluster != null && storedCluster.userIntent.isProviderSpecsOnly());
        if (usesProviderSpecs) {
          applyClusterInstanceTagsToProviderSpecs(clusterEditSpec, storedCluster);
        }
        checkNoSingleProviderFields(
            usesProviderSpecs,
            clusterEditSpec.getNodeSpec(),
            hasProviderEditSpecFields(clusterEditSpec.getProviderSpec()),
            clusterEditSpec.getInstanceTags(),
            providerInstanceTags(storedCluster, clusterEditSpec.getProviderSpecs()));
        if (usesProviderSpecs) {
          clusterEditSpec.setInstanceTags(null);
        }
      }
      // The primary and its read replicas must all have provider specifications or none of them,
      // and there is no way back. Only the clusters the request lists with provider_specs move to
      // them, so it has to list every cluster without them.
      Predicate<Cluster> usesProviderSpecsAfterEdit =
          c -> c.userIntent.isProviderSpecsOnly() || convertedClusters.contains(c.uuid);
      if (dbUniverse.getUniverseDetails().clusters.stream().anyMatch(usesProviderSpecsAfterEdit)) {
        for (Cluster cluster : dbUniverse.getUniverseDetails().clusters) {
          if (!cluster.userIntent.isMulticloudSupport()
              && !convertedClusters.contains(cluster.uuid)) {
            throw new PlatformServiceException(BAD_REQUEST, EDIT_PROVIDER_SPECS_MIX_ERROR);
          }
        }
      }
    }
    UniverseSpec v2Universe =
        UniverseDefinitionTaskParamsMapper.INSTANCE.toV2UniverseSpec(
            dbUniverse.getUniverseDetails());
    // A placement-only edit of a cluster with stored partitions would otherwise be a no-op: the
    // stored partitions win. Clusters without stored partitions (e.g. an old geo-partitioned
    // primary) are skipped, so this runs for every edit.
    verifyPartitionsEdit(universeEditSpec, v2Universe, dbUniverse);
    ClusterSpec primaryV2Cluster =
        v2Universe.getClusters().stream()
            .filter(c -> ClusterTypeEnum.PRIMARY.equals(c.getClusterType()))
            .findAny()
            .orElseThrow(
                () ->
                    new PlatformServiceException(
                        INTERNAL_SERVER_ERROR, "Cannot find primary cluster in db"));
    boolean isRRListed =
        universeEditSpec.getClusters().stream()
            .anyMatch(c -> !c.getUuid().equals(primaryV2Cluster.getUuid()));
    boolean isPrimaryEdited =
        universeEditSpec.getClusters().stream()
            .anyMatch(c -> c.getUuid().equals(primaryV2Cluster.getUuid()));
    // map universeEditSpec to v1 universe details
    UniverseDefinitionTaskParams v1DefnParams =
        UniverseDefinitionTaskParamsMapper.INSTANCE.toV1UniverseDefinitionTaskParamsFromEditSpec(
            universeEditSpec, dbUniverse.getUniverseDetails());
    UniverseConfigureTaskParams v1Params =
        UniverseDefinitionTaskParamsMapper.INSTANCE.toUniverseConfigureTaskParams(
            v1DefnParams, request);

    Map<UUID, ClusterEditSpec> editedNodesClusters =
        universeEditSpec.getClusters().stream()
            .filter(c -> c.getNodeSpec() != null)
            .collect(
                Collectors.toMap(
                    c -> c.getUuid(),
                    c -> c,
                    (spec1, spec2) -> {
                      throw new PlatformServiceException(
                          BAD_REQUEST,
                          "Found duplicate ClusterEditSpec with UUID: " + spec1.getUuid());
                    }));

    for (Cluster cluster : v1Params.clusters) {
      // Since in V2 API is based on partial updates,
      // we cannot detect the case when these fields are removed (during dedicated mode switch)
      // Keeping these fields will lead to error in validation.
      clearNonDedicatedFields(cluster.userIntent);

      // The mapper keeps k8s resource specs that node_spec omits. They stay valid only while the
      // instance type is unchanged. On an instance type change, omitted specs are derived from the
      // new instance type with custom resources, and dropped otherwise so stale specs don't hide
      // the instance type change.
      ClusterEditSpec clusterEditSpec = editedNodesClusters.get(cluster.uuid);
      if (clusterEditSpec != null && Util.isKubernetesBased(cluster)) {
        ClusterNodeSpec nodeSpec = clusterEditSpec.getNodeSpec();
        UUID providerUUID = Util.getSingleProviderUUID(cluster);
        String instanceType = cluster.userIntent.getBaseInstanceType(providerUUID);
        if (!Objects.equals(instanceType, savedInstanceTypes.get(cluster.uuid))) {
          if (nodeSpec.getK8sTserverResourceSpec() == null) {
            KubernetesUtil.clearK8sNodeResourceSpec(cluster.userIntent, ServerType.TSERVER);
          }
          if (nodeSpec.getK8sMasterResourceSpec() == null) {
            KubernetesUtil.clearK8sNodeResourceSpec(cluster.userIntent, ServerType.MASTER);
          }
          fillAndVerifyK8sResourceSpecs(cluster);
        }
      }
    }
    // As in V1, a listed cluster stored with provider specifications keeps them; clusters the
    // request leaves out are not touched. The stored state is read from the snapshot taken before
    // the mapping, which writes into the universe's details.
    if (Util.isV2LegacyFieldsConversionEnabled(confGetter)) {
      UniverseDefinitionTaskParams storedDetails =
          Json.fromJson(dbUniverseDetailsJson, UniverseDefinitionTaskParams.class);
      Set<UUID> listedClusters =
          universeEditSpec.getClusters().stream()
              .map(ClusterEditSpec::getUuid)
              .collect(Collectors.toSet());
      for (Cluster cluster : v1Params.clusters) {
        Cluster stored = storedDetails.getClusterByUuid(cluster.uuid);
        if (listedClusters.contains(cluster.uuid)
            && stored != null
            && stored.userIntent.isMulticloudSupport()) {
          Util.convertOldSchemaToProviderSpecification(confGetter, cluster.userIntent);
        }
      }
    }
    log.debug("Edit Universe translated to v1 spec: {}", prettyPrint(v1Params));
    if (oldGeoPartitioned) {
      checkOldGeoPartitionedConversionAllowed(dbUniverse, v1Params);
    }
    // dbUniverse.getUniverseDetails() was the MapStruct @MappingTarget above, so it already holds
    // the request. Compare and validate against the stored universe instead.
    Universe storedUniverse = Universe.getOrBadRequest(dbUniverse.getUniverseUUID());
    // Universe-wide settings such as networking_spec.assign_public_ip reach the read replica's
    // intent without the read replica being listed in clusters. Configure it anyway, or its nodes
    // keep the old setting while its stored intent says the new one.
    boolean isRREdited =
        isRRListed
            || v1Params.getReadOnlyClusters().stream()
                .anyMatch(
                    c -> UniverseCRUDHandler.areNodeSettingsChanged(v1Params, storedUniverse, c));

    // edit universe with v1 spec
    v1Params.clusterOperation = UniverseConfigureTaskParams.ClusterOperationType.EDIT;
    v1Params.currentClusterType = ClusterType.PRIMARY;
    // configure() reads newUI for the current cluster only, so decide it per cluster: an old
    // geo-partitioned primary must stay on the default-region path even if its read replica has
    // partitions.
    boolean primaryUsesPartitions = usePartitionsPath(ClusterType.PRIMARY, v1Params);
    v1Params.newUI = primaryUsesPartitions;
    if (primaryUsesPartitions) {
      dropDefaultRegion(v1Params, ClusterType.PRIMARY);
    }

    universeCRUDHandler.configure(customer, v1Params);
    // Handle ASYNC cluster edit
    if (isRREdited) {
      v1Params.currentClusterType = ClusterType.ASYNC;
      prepareReadReplicas(v1Params, primaryUsesPartitions);
      universeCRUDHandler.configure(customer, v1Params);
      // The submitted task params and the audit entry should show the primary's path.
      v1Params.newUI = primaryUsesPartitions;
    }

    Cluster primaryCluster = v1Params.getPrimaryCluster();
    for (Cluster readOnlyCluster : dbUniverse.getUniverseDetails().getReadOnlyClusters()) {
      UniverseCRUDHandler.validateConsistency(primaryCluster, readOnlyCluster);
    }
    // Since we are starting edit task directly instead of calling UniverseCRUDHandler,
    // have to validate it here.
    if (isPrimaryEdited) {
      PlacementInfoUtil.validateNoZoneDuplicates(primaryCluster.getOverallPlacement());
    }
    if (isRREdited && !v1Params.getReadOnlyClusters().isEmpty()) {
      PlacementInfoUtil.validateNoZoneDuplicates(
          v1Params.getReadOnlyClusters().get(0).getOverallPlacement());
    }
    universeCRUDHandler.checkCanEdit(customer, storedUniverse);
    universeCRUDHandler.checkTaskParamsForUpdate(storedUniverse, customer, v1Params, false);

    TaskType taskType = TaskType.EditUniverse;
    if (Util.isKubernetesBasedUniverse(dbUniverse)) {
      taskType = TaskType.EditKubernetesUniverse;
      universeCRUDHandler.notHelm2LegacyOrBadRequest(dbUniverse);
      universeCRUDHandler.checkHelmChartExists(primaryCluster.userIntent.ybSoftwareVersion);
      // Unlike the v1 flow, the v2 edit path submits the task directly instead of going through
      // UniverseCRUDHandler.update() -> updatePrimaryCluster()/updateCluster(). Replicate the
      // K8s-specific pre-submit placement finalization those methods perform. In particular,
      // applyK8sStsIndexIncrement() bumps the per-AZ statefulset index whenever configure() marked
      // nodes as both ToBeAdded and ToBeRemoved in the same AZ; EditKubernetesUniverse relies on
      // that index change (via getPodsToAdd/getPodsToRemove) to detect and trigger a full move.
      // Without this, a v2 full move (e.g. instance type / storage class change) would silently
      // become a no-op.
      //
      // Note: userIntent volume overrides are already generated per-cluster inside configure() for
      // EDIT (see UniverseCRUDHandler.configure), and they are keyed only on the AZ set, not on the
      // statefulset index, so there is no need to regenerate them here.
      applyK8sPlacementFinalization(savedK8sStsIndices, v1Params, primaryCluster);
      if (isRREdited && !v1Params.getReadOnlyClusters().isEmpty()) {
        applyK8sPlacementFinalization(
            savedK8sStsIndices, v1Params, v1Params.getReadOnlyClusters().get(0));
      }
    } else {
      universeCRUDHandler.mergeNodeExporterInfo(dbUniverse, v1Params);
    }
    v1Params.rootCA = universeCRUDHandler.checkValidRootCA(dbUniverse.getUniverseDetails().rootCA);
    UUID taskUUID = commissioner.submit(taskType, v1Params);
    log.info(
        "Submitted {} for {} : {}, task uuid = {}.",
        taskType,
        uniUUID,
        dbUniverse.getName(),
        taskUUID);
    CustomerTask.create(
        customer,
        dbUniverse.getUniverseUUID(),
        taskUUID,
        CustomerTask.TargetType.Universe,
        CustomerTask.TaskType.Update,
        dbUniverse.getName(),
        CustomerTaskManager.getCustomTaskName(CustomerTask.TaskType.Update, v1Params, null));
    // Additional audit call so that old UI can show changes for edit operation.
    auditService()
        .createAuditEntryWithReqBody(
            request,
            Audit.TargetType.Universe,
            dbUniverse.getUniverseUUID().toString(),
            Audit.ActionType.Update,
            Json.toJson(v1Params),
            taskUUID,
            dbUniverseDetailsJson);
    return new YBATask().resourceUuid(uniUUID).taskUuid(taskUUID);
  }

  /** Per-AZ Kubernetes statefulset indices as persisted on the universe. */
  private static class K8sStsIndices {
    private final int masterStsIndex;
    private final int tsStsIndex;

    K8sStsIndices(PlacementInfo.PlacementAZ az) {
      this.masterStsIndex = az.masterStsIndex;
      this.tsStsIndex = az.tsStsIndex;
    }
  }

  /**
   * Snapshots the server-managed Kubernetes statefulset indices ({@code masterStsIndex} / {@code
   * tsStsIndex}) of the persisted universe, keyed by cluster UUID and then AZ UUID.
   *
   * <p>This must be called before the v2 edit spec is mapped onto {@code
   * dbUniverse.getUniverseDetails()}: that mapping is done in place (the details object is the
   * MapStruct {@code @MappingTarget}), so afterwards the "existing" universe object already carries
   * the requested placement and is no longer a source of truth for these indices.
   *
   * @param dbUniverse the existing universe, before any edit-spec mapping is applied
   */
  private static Map<UUID, Map<UUID, K8sStsIndices>> captureK8sStsIndices(Universe dbUniverse) {
    Map<UUID, Map<UUID, K8sStsIndices>> stsIndicesPerCluster = new HashMap<>();
    for (Cluster dbCluster : dbUniverse.getUniverseDetails().clusters) {
      // EditKubernetesUniverse compares against cluster.placementInfo, so prefer that; fall back to
      // the partition-derived placement when it is not set.
      PlacementInfo dbPlacement =
          dbCluster.placementInfo != null
              ? dbCluster.placementInfo
              : dbCluster.getOverallPlacement();
      if (dbPlacement == null) {
        continue;
      }
      Map<UUID, K8sStsIndices> stsIndicesPerAz = new HashMap<>();
      dbPlacement
          .azStream()
          .forEach(az -> stsIndicesPerAz.putIfAbsent(az.uuid, new K8sStsIndices(az)));
      stsIndicesPerCluster.put(dbCluster.uuid, stsIndicesPerAz);
    }
    return stsIndicesPerCluster;
  }

  /**
   * Finalizes a Kubernetes cluster's placement before submitting an edit task, mirroring the
   * K8s-specific handling in {@code UniverseCRUDHandler.updatePrimaryCluster()} / {@code
   * updateCluster()}. This is required because the v2 edit path submits the task directly rather
   * than routing through {@code UniverseCRUDHandler.update()}.
   *
   * <p>First, the persisted per-AZ statefulset indices are re-hydrated from the snapshot taken
   * before the edit spec was mapped (see {@link #reconcileK8sStsIndicesFromExisting}). This is
   * required because the v2 API is spec-based and the placement schema ({@code PlacementAZ.yaml})
   * does not carry these server-managed indices; any edit that reconstructs the placement (or
   * partition placements) from the spec would otherwise reset them to 0 and diverge from the
   * deployed statefulset generation.
   *
   * <p>Then {@link PlacementInfoUtil#applyK8sStsIndexIncrement} bumps the per-AZ statefulset index
   * for AZs undergoing a full move (nodes both ToBeAdded and ToBeRemoved), which is the signal
   * {@code EditKubernetesUniverse} uses (via getPodsToAdd/getPodsToRemove) to trigger a full move.
   *
   * @param savedK8sStsIndices statefulset indices captured from the universe before edit mapping
   * @param taskParams the configured v1 edit params
   * @param cluster the Kubernetes cluster (primary or read-replica) to finalize
   */
  private void applyK8sPlacementFinalization(
      Map<UUID, Map<UUID, K8sStsIndices>> savedK8sStsIndices,
      UniverseDefinitionTaskParams taskParams,
      Cluster cluster) {
    reconcileK8sStsIndicesFromExisting(savedK8sStsIndices, cluster);
    PlacementInfoUtil.applyK8sStsIndexIncrement(
        cluster, taskParams.getNodesInCluster(cluster.uuid));
  }

  /**
   * Restores the server-managed Kubernetes statefulset indices ({@code masterStsIndex} / {@code
   * tsStsIndex}) onto the configured cluster placement (and every partition placement) from the
   * snapshot of the existing universe, matched by AZ UUID.
   *
   * <p>These indices are internal bookkeeping that must stay in sync with the physically-deployed
   * statefulsets, and they are deliberately absent from the v2 API schema. Since a v2 edit may
   * rebuild {@link PlacementInfo} or partition placements from the request spec, the indices can be
   * silently reset to 0 during mapping/configure. Re-hydrating them here (before applying the
   * full-move increment) keeps the persisted state aligned with reality for every edit, not just
   * full moves. AZs absent from the existing placement (newly added) correctly retain the default
   * 0.
   *
   * @param savedK8sStsIndices statefulset indices captured from the universe before edit mapping
   * @param cluster the configured cluster whose placement/partitions should be reconciled
   */
  private void reconcileK8sStsIndicesFromExisting(
      Map<UUID, Map<UUID, K8sStsIndices>> savedK8sStsIndices, Cluster cluster) {
    Map<UUID, K8sStsIndices> dbAzByUuid = savedK8sStsIndices.get(cluster.uuid);
    if (MapUtils.isEmpty(dbAzByUuid)) {
      // Newly added cluster: there is no prior statefulset generation to preserve.
      return;
    }
    if (cluster.placementInfo != null) {
      restoreStsIndices(cluster.placementInfo, dbAzByUuid);
    }
    if (!CollectionUtils.isEmpty(cluster.getPartitions())) {
      for (UniverseDefinitionTaskParams.PartitionInfo partition : cluster.getPartitions()) {
        if (partition.getPlacement() != null) {
          restoreStsIndices(partition.getPlacement(), dbAzByUuid);
        }
      }
    }
  }

  private static void restoreStsIndices(
      PlacementInfo placementInfo, Map<UUID, K8sStsIndices> dbAzByUuid) {
    placementInfo
        .azStream()
        .forEach(
            az -> {
              K8sStsIndices dbAz = dbAzByUuid.get(az.uuid);
              if (dbAz != null) {
                az.masterStsIndex = dbAz.masterStsIndex;
                az.tsStsIndex = dbAz.tsStsIndex;
              }
            });
  }

  private void checkCreateSpecProviders(UUID cUUID, UniverseCreateSpec universeSpec) {
    if (universeSpec.getSpec() == null || universeSpec.getSpec().getClusters() == null) {
      return;
    }
    // An empty provider_specs counts as absent. Clear it so the mapper's inheritance
    // (UniverseDefinitionTaskParamsDecorator) agrees: its null-checking deep copy would otherwise
    // copy the empty list over a replica's inherited one.
    universeSpec.getSpec().getClusters().stream()
        .filter(c -> c.getProviderSpecs() != null && c.getProviderSpecs().isEmpty())
        .forEach(c -> c.setProviderSpecs(null));
    List<ClusterPerProviderSpec> primaryProviderSpecs =
        universeSpec.getSpec().getClusters().stream()
            .filter(c -> ClusterTypeEnum.PRIMARY.equals(c.getClusterType()))
            .map(ClusterSpec::getProviderSpecs)
            .filter(Objects::nonNull)
            .findAny()
            .orElse(null);
    for (ClusterSpec clusterSpec : universeSpec.getSpec().getClusters()) {
      if (clusterSpec.getProviderSpec() != null
          && clusterSpec.getProviderSpec().getProvider() != null) {
        Provider.getOrBadRequest(cUUID, clusterSpec.getProviderSpec().getProvider());
      }
      validateProviderSpecs(cUUID, clusterSpec.getProviderSpecs(), null);
      if (!ClusterTypeEnum.PRIMARY.equals(clusterSpec.getClusterType())
          && !CollectionUtils.isEmpty(clusterSpec.getProviderSpecs())
          && CollectionUtils.isEmpty(primaryProviderSpecs)) {
        throw new PlatformServiceException(BAD_REQUEST, RR_PROVIDER_SPECS_ERROR);
      }
      // A read replica without its own provider_specs inherits the primary's.
      List<ClusterPerProviderSpec> providerSpecs =
          clusterSpec.getProviderSpecs() != null
                  || ClusterTypeEnum.PRIMARY.equals(clusterSpec.getClusterType())
              ? clusterSpec.getProviderSpecs()
              : primaryProviderSpecs;
      ClusterProviderSpec providerSpec = clusterSpec.getProviderSpec();
      boolean usesProviderSpecs = !CollectionUtils.isEmpty(providerSpecs);
      checkNoSingleProviderFields(
          usesProviderSpecs,
          clusterSpec.getNodeSpec(),
          providerSpec != null
              && !providerSpec.equals(
                  new ClusterProviderSpec()
                      .regionList(providerSpec.getRegionList())
                      .preferredRegion(providerSpec.getPreferredRegion())),
          clusterSpec.getInstanceTags(),
          providerInstanceTags(null, providerSpecs));
      if (usesProviderSpecs) {
        clusterSpec.setInstanceTags(null);
      }
    }
  }

  // Once a cluster is on provider specifications, the mappers clear its single-provider fields
  // (Util.cleanOldProviderFields), so a request setting them with provider_specs would lose them.
  // Only node_spec.dedicated_nodes and provider_spec's regions apply to the whole cluster.
  // instance_tags equal to the tags of every provider are allowed, as the UI sends a cluster's tags
  // at both levels; the caller then drops them.
  private static void checkNoSingleProviderFields(
      boolean usesProviderSpecs,
      ClusterNodeSpec nodeSpec,
      boolean hasProviderSpecFields,
      Map<String, String> instanceTags,
      Collection<Map<String, String>> providerInstanceTags) {
    if (!usesProviderSpecs) {
      return;
    }
    List<String> fields = new ArrayList<>();
    if (nodeSpec != null
        && !nodeSpec.equals(new ClusterNodeSpec().dedicatedNodes(nodeSpec.getDedicatedNodes()))) {
      fields.add("node_spec");
    }
    if (hasProviderSpecFields) {
      fields.add("provider_spec");
    }
    if (MapUtils.isNotEmpty(instanceTags)
        && !providerInstanceTags.stream()
            .allMatch(tags -> instanceTags.equals(MapUtils.emptyIfNull(tags)))) {
      fields.add("instance_tags");
    }
    if (!fields.isEmpty()) {
      throw new PlatformServiceException(
          BAD_REQUEST,
          String.join(", ", fields)
              + " cannot be set on a cluster with provider_specs; set them per provider in"
              + " provider_specs. Only node_spec.dedicated_nodes and the regions of"
              + " provider_spec apply to the whole cluster.");
    }
  }

  // A cluster edit that sets instance_tags only at the cluster level sets them on every provider of
  // the cluster that can have tags.
  private static void applyClusterInstanceTagsToProviderSpecs(
      ClusterEditSpec clusterEditSpec, @Nullable Cluster storedCluster) {
    Map<String, String> instanceTags = clusterEditSpec.getInstanceTags();
    List<ClusterPerProviderSpec> providerSpecs =
        clusterEditSpec.getProviderSpecs() == null
            ? new ArrayList<>()
            : new ArrayList<>(clusterEditSpec.getProviderSpecs());
    if (instanceTags == null
        || providerSpecs.stream()
            .anyMatch(spec -> spec != null && spec.getInstanceTags() != null)) {
      return;
    }
    Set<UUID> providers = new LinkedHashSet<>();
    for (ClusterPerProviderSpec spec : providerSpecs) {
      if (spec != null && spec.getProvider() != null) {
        providers.add(spec.getProvider());
      }
    }
    if (storedCluster != null) {
      UserIntent intent = storedCluster.userIntent;
      if (!CollectionUtils.isEmpty(intent.providerSpecifications)) {
        for (ProviderSpecification spec : intent.providerSpecifications) {
          if (providers.add(spec.getProviderUUID())) {
            providerSpecs.add(new ClusterPerProviderSpec().provider(spec.getProviderUUID()));
          }
        }
      } else if (!StringUtils.isBlank(intent.provider)) {
        UUID provider = UUID.fromString(intent.provider);
        if (providers.add(provider)) {
          providerSpecs.add(new ClusterPerProviderSpec().provider(provider));
        }
      }
    }
    for (ClusterPerProviderSpec spec : providerSpecs) {
      if (spec != null && spec.getProvider() != null && canHaveInstanceTags(spec.getProvider())) {
        spec.setInstanceTags(new LinkedHashMap<>(instanceTags));
      }
    }
    clusterEditSpec.setProviderSpecs(providerSpecs);
  }

  // An unknown provider counts as able to have tags; validateProviderSpecs rejects it.
  private static boolean canHaveInstanceTags(UUID providerUuid) {
    return Provider.maybeGet(providerUuid)
        .map(p -> Provider.InstanceTagsEnabledProviders.contains(p.getCloudCode()))
        .orElse(true);
  }

  // The instance tags of each provider of the cluster that can have tags, once providerSpecs
  // applies to storedCluster (null when the specs replace the stored ones): a provider spec
  // without tags keeps the stored.
  private static Collection<Map<String, String>> providerInstanceTags(
      @Nullable Cluster storedCluster, @Nullable List<ClusterPerProviderSpec> providerSpecs) {
    Map<UUID, Map<String, String>> tagsByProvider = new HashMap<>();
    if (storedCluster != null) {
      UserIntent intent = storedCluster.userIntent;
      if (!CollectionUtils.isEmpty(intent.providerSpecifications)) {
        for (ProviderSpecification spec : intent.providerSpecifications) {
          tagsByProvider.put(spec.getProviderUUID(), spec.getInstanceTags());
        }
      } else if (!StringUtils.isBlank(intent.provider)) {
        tagsByProvider.put(UUID.fromString(intent.provider), intent.instanceTags);
      }
    }
    if (providerSpecs != null) {
      for (ClusterPerProviderSpec spec : providerSpecs) {
        if (spec == null || spec.getProvider() == null) {
          continue;
        }
        if (spec.getInstanceTags() != null) {
          tagsByProvider.put(spec.getProvider(), spec.getInstanceTags());
        } else {
          tagsByProvider.putIfAbsent(spec.getProvider(), null);
        }
      }
    }
    tagsByProvider.keySet().removeIf(provider -> !canHaveInstanceTags(provider));
    return tagsByProvider.values();
  }

  private static boolean hasProviderEditSpecFields(ClusterProviderEditSpec providerSpec) {
    return providerSpec != null
        && !providerSpec.equals(
            new ClusterProviderEditSpec().regionList(providerSpec.getRegionList()));
  }

  private static void checkProviderSpecificationsSupported(Collection<Common.CloudType> types) {
    for (Common.CloudType type : types) {
      if (!Util.supportsProviderSpecifications(type)) {
        throw new PlatformServiceException(BAD_REQUEST, UNSUPPORTED_PROVIDER_SPECS_ERROR + type);
      }
    }
  }

  // The mappers and the v1 handlers look providers up by UUID alone, so a provider of another
  // customer has to be rejected before the spec is mapped.
  // storedCluster is the cluster the specs apply to, or the one it is copied from; null on create.
  private void validateProviderSpecs(
      UUID cUUID, List<ClusterPerProviderSpec> providerSpecs, @Nullable Cluster storedCluster) {
    if (CollectionUtils.isEmpty(providerSpecs)) {
      return;
    }
    // The v1 API shows provider specifications as the single-provider fields only when multicloud
    // is enabled, so without it a cluster moved to them has no provider for v1 clients. A cluster
    // already stored with them has that problem anyway, so it can still be edited.
    if (!confGetter.getGlobalConf(GlobalConfKeys.multicloudEnabled)
        && (storedCluster == null || !storedCluster.userIntent.isMulticloudSupport())) {
      throw new PlatformServiceException(
          BAD_REQUEST, "provider_specs requires yb.multicloud.enabled to be set");
    }
    // Checked by provider type only: Util.isMulticloudEnabled also reads yb.multicloud.enabled,
    // which would undo the exception above. The stored cluster's types count too, so provider_specs
    // can't move a cluster of an unsupported type to them or add a provider to it.
    if (storedCluster != null) {
      checkProviderSpecificationsSupported(storedCluster.userIntent.getAllCloudTypes());
    }
    for (ClusterPerProviderSpec providerSpec : providerSpecs) {
      if (providerSpec != null && providerSpec.getProvider() != null) {
        Provider provider = Provider.getOrBadRequest(cUUID, providerSpec.getProvider());
        checkProviderSpecificationsSupported(List.of(provider.getCloudCode()));
      }
    }
  }

  private static void checkKubernetesReadReplicas(Cluster primary, List<Cluster> readReplicas) {
    if (primary == null) {
      return;
    }
    boolean primaryIsK8s =
        primary.userIntent.getAllCloudTypes().contains(Common.CloudType.kubernetes);
    for (Cluster readReplica : readReplicas) {
      List<Common.CloudType> cloudTypes = readReplica.userIntent.getAllCloudTypes();
      if (primaryIsK8s
          && cloudTypes.stream().anyMatch(cloudType -> cloudType != Common.CloudType.kubernetes)) {
        throw new PlatformServiceException(
            BAD_REQUEST, "A read replica of a Kubernetes universe must use a Kubernetes provider");
      }
      if (!primaryIsK8s && cloudTypes.contains(Common.CloudType.kubernetes)) {
        throw new PlatformServiceException(
            BAD_REQUEST, "A read replica of a non-Kubernetes universe cannot use Kubernetes");
      }
    }
  }

  public YBATask addCluster(
      Request request, UUID cUUID, UUID uniUUID, ClusterAddSpec clusterAddSpec) {
    Customer customer = Customer.getOrNotFound(cUUID);
    Universe dbUniverse = Universe.getOrBadRequest(uniUUID, customer);
    boolean primaryUsesPartitions =
        usePartitionsPath(ClusterType.PRIMARY, dbUniverse.getUniverseDetails());
    log.info("Add cluster to Universe with v2 spec: {}", prettyPrint(clusterAddSpec));
    markProviderSpecsClustersWithoutConversion(dbUniverse.getUniverseDetails());
    validateProviderSpecs(
        cUUID,
        clusterAddSpec.getProviderSpecs(),
        dbUniverse.getUniverseDetails().getPrimaryCluster());
    // The read replica starts as a copy of the primary.
    boolean primaryUsesProviderSpecs =
        dbUniverse.getUniverseDetails().getPrimaryCluster().userIntent.isProviderSpecsOnly();
    if (!CollectionUtils.isEmpty(clusterAddSpec.getProviderSpecs()) && !primaryUsesProviderSpecs) {
      throw new PlatformServiceException(BAD_REQUEST, RR_PROVIDER_SPECS_ERROR);
    }
    // A read replica on provider_specs can't take node_spec or instance_tags, so it would only get
    // the primary's providers; it has to state its own.
    if (CollectionUtils.isEmpty(clusterAddSpec.getProviderSpecs()) && primaryUsesProviderSpecs) {
      throw new PlatformServiceException(
          BAD_REQUEST,
          "provider_specs is required to add a read replica to a universe whose primary cluster"
              + " uses provider_specs");
    }
    boolean usesProviderSpecs = !CollectionUtils.isEmpty(clusterAddSpec.getProviderSpecs());
    checkNoSingleProviderFields(
        usesProviderSpecs,
        clusterAddSpec.getNodeSpec(),
        hasProviderEditSpecFields(clusterAddSpec.getProviderSpec()),
        clusterAddSpec.getInstanceTags(),
        providerInstanceTags(null, clusterAddSpec.getProviderSpecs()));
    if (usesProviderSpecs) {
      clusterAddSpec.setInstanceTags(null);
    }

    UniverseConfigureTaskParams v1Params =
        UniverseDefinitionTaskParamsMapper.INSTANCE.toUniverseConfigureTaskParams(
            dbUniverse.getUniverseDetails(), request);
    v1Params.clusterOperation = UniverseConfigureTaskParams.ClusterOperationType.CREATE;
    v1Params.currentClusterType = ClusterType.ASYNC;
    // to construct the new v1 cluster, start with a copy of primary cluster
    Cluster primaryCluster = dbUniverse.getUniverseDetails().getPrimaryCluster();
    Cluster newReadReplica = new Cluster(ClusterType.ASYNC, primaryCluster.userIntent.clone());
    // overwrite the copy of primary cluster with user provided spec for read replica
    newReadReplica.setUuid(UUID.randomUUID());
    boolean k8sCustomResources =
        Util.isKubernetesBased(newReadReplica)
            && confGetter.getGlobalConf(GlobalConfKeys.usek8sCustomResources);
    if (Util.isKubernetesBased(newReadReplica)) {
      if (!k8sCustomResources) {
        // Pods are sized from the instance type; the primary's spec is not inherited.
        KubernetesUtil.clearK8sNodeResourceSpec(newReadReplica.userIntent, ServerType.TSERVER);
      }
    }
    // A primary stored with a single provider specification that isn't on provider_specs (v1 writes
    // one when multicloud is enabled) passes it to the copy. The request's single-provider fields
    // edit it as the old fields, and it moves back after.
    boolean replicaEditsSingleSpec =
        !primaryUsesProviderSpecs && newReadReplica.userIntent.isMulticloudSupport();
    if (replicaEditsSingleSpec) {
      Util.doConvertSingleProviderSpecToOldSchema(newReadReplica.userIntent);
    }
    newReadReplica = ClusterMapper.INSTANCE.overwriteClusterAddSpec(clusterAddSpec, newReadReplica);
    if (replicaEditsSingleSpec) {
      Util.doConvertOldSchemaToProviderSpecification(newReadReplica.userIntent);
    }
    checkKubernetesReadReplicas(
        dbUniverse.getUniverseDetails().getPrimaryCluster(), List.of(newReadReplica));
    if (Util.isKubernetesBased(newReadReplica)) {
      // A read replica has no masters.
      KubernetesUtil.clearK8sNodeResourceSpec(newReadReplica.userIntent, ServerType.MASTER);
    }
    if (k8sCustomResources
        && (clusterAddSpec.getNodeSpec() == null
            || clusterAddSpec.getNodeSpec().getK8sTserverResourceSpec() == null)) {
      // The mapper keeps the tserver spec cloned from the primary when node_spec omits it. It is
      // valid only for the primary's instance type; for another one it is derived below.
      String primaryInstanceType =
          primaryCluster.userIntent.getBaseInstanceType(Util.getSingleProviderUUID(primaryCluster));
      String replicaInstanceType =
          newReadReplica.userIntent.getBaseInstanceType(Util.getSingleProviderUUID(newReadReplica));
      if (!Objects.equals(primaryInstanceType, replicaInstanceType)) {
        KubernetesUtil.clearK8sNodeResourceSpec(newReadReplica.userIntent, ServerType.TSERVER);
      }
    }
    // The UI fills the read replica's gflags from the primary's GET response, which redacts the
    // sensitive ones, so restore them from the primary the way a gflags upgrade does.
    if (RedactingService.isGFlagsSensitiveDataApiRedactionEnabled()) {
      newReadReplica.userIntent.specificGFlags =
          GFlagsUtil.mergeSensitiveSpecificGFlags(
              primaryCluster.userIntent.specificGFlags,
              newReadReplica.userIntent.specificGFlags,
              gFlagsValidation,
              primaryCluster.userIntent.ybSoftwareVersion);
      // The primary may store the restored values untrimmed, and the line break check rejects a
      // trailing newline.
      GFlagsUtil.trimFlags(newReadReplica.userIntent.specificGFlags);
    }
    // Intent is cloned from primary. Omitted dedicated_nodes must default to false (schema),
    // not inherit dedicated mode from the primary cluster.
    if (clusterAddSpec.getDedicatedNodes() == null
        && (clusterAddSpec.getNodeSpec() == null
            || clusterAddSpec.getNodeSpec().getDedicatedNodes() == null)) {
      newReadReplica.userIntent.dedicatedNodes = false;
    }
    // Copied from a dedicated primary; clear fields for non-dedicated RR.
    clearNonDedicatedFields(newReadReplica.userIntent);
    // prepare the v1Params with only the read replica cluster in the payload
    v1Params.clusters.clear();
    v1Params.clusters.add(newReadReplica);

    prepareReadReplicas(v1Params, primaryUsesPartitions);
    fillAndVerifyK8sResourceSpecs(newReadReplica);

    universeCRUDHandler.configure(customer, v1Params);

    // start the add cluster task
    UUID taskUUID = universeCRUDHandler.createCluster(customer, dbUniverse, v1Params);
    return new YBATask().resourceUuid(newReadReplica.uuid).taskUuid(taskUUID);
  }

  // Drop settings cloned from a dedicated primary onto a non-dedicated cluster.
  private static void clearNonDedicatedFields(UserIntent userIntent) {
    if (userIntent == null || userIntent.dedicatedNodes) {
      return;
    }
    // Legacy fields are what configure() rejects. The specification initializer only updates
    // provider specs, and there is no provider UUID to iterate before one is chosen.
    userIntent.masterInstanceType = null;
    userIntent.masterDeviceInfo = null;
    userIntent
        .getAllProviderUUIDs()
        .forEach(
            providerUUID -> {
              Util.providerInitializerForExistingIntent(userIntent, providerUUID)
                  .setMasterInstanceType(null)
                  .setMasterDeviceInfo(null);
            });
    UserIntentOverrides overrides = userIntent.getUserIntentOverrides();
    if (overrides != null && overrides.getPerProcess() != null) {
      // Otherwise after dedicated->non-dedicated switch, any tserver overrides that remain will
      // take precedence over the main field (which the UI uses for non-dedicated configuration).
      overrides.getPerProcess().clear();
    }
  }

  public YBATask deleteReadReplicaCluster(
      UUID cUUID, UUID uniUUID, UUID clsUUID, Boolean forceDelete) {
    Customer customer = Customer.getOrNotFound(cUUID);
    Universe universe = Universe.getOrBadRequest(uniUUID, customer);

    UUID taskUUID = universeCRUDHandler.clusterDelete(customer, universe, clsUUID, forceDelete);
    return new YBATask().resourceUuid(uniUUID).taskUuid(taskUUID);
  }

  public YBATask deleteUniverse(UUID cUUID, UUID uniUUID, UniverseDeleteSpec universeDeleteSpec)
      throws JsonProcessingException {
    boolean isForceDelete =
        universeDeleteSpec != null ? universeDeleteSpec.getIsForceDelete() : false;
    boolean isDeleteBackups =
        universeDeleteSpec != null ? universeDeleteSpec.getIsDeleteBackups() : false;
    boolean isDeleteAssociatedCerts =
        universeDeleteSpec != null ? universeDeleteSpec.getIsDeleteAssociatedCerts() : false;
    log.info("Starting v2 delete universe with UUID: {}", uniUUID);
    Customer customer = Customer.getOrNotFound(cUUID);
    Universe universe = Universe.getOrBadRequest(uniUUID, customer);
    UUID taskUuid =
        universeCRUDHandler.destroy(
            customer, universe, isForceDelete, isDeleteBackups, isDeleteAssociatedCerts);
    // construct a v2 Task to return from here
    YBATask ybaTask = new YBATask().taskUuid(taskUuid).resourceUuid(universe.getUniverseUUID());

    log.info("Started delete universe task {}", prettyPrint(ybaTask));
    return ybaTask;
  }

  public InputStream detachUniverse(
      Request request, UUID customerUUID, UUID universeUUID, DetachUniverseSpec detachUniverseSpec)
      throws IOException {
    checkAttachDetachEnabled();
    log.debug(
        "Attach Detach Universe spec will include releases: {}",
        !detachUniverseSpec.getSkipReleases());
    Customer customer = Customer.getOrNotFound(customerUUID);
    Universe universe = Universe.getOrBadRequest(universeUUID, customer);
    Util.validateUniverseOwnershipAndNotDetached(
        universe, configHelper, ysqlQueryExecutor, confGetter);

    // Validate DB version supports attach/detach
    String dbVersion =
        universe.getUniverseDetails().getPrimaryCluster().userIntent.ybSoftwareVersion;
    validateUniverseVersionForAttachDetach(dbVersion);

    Provider provider =
        Provider.getOrBadRequest(
            UUID.fromString(universe.getUniverseDetails().getPrimaryCluster().userIntent.provider));

    List<InstanceType> instanceTypes =
        InstanceType.findByProvider(
            provider,
            confGetter,
            confGetter.getConfForScope(provider, ProviderConfKeys.allowUnsupportedInstances));

    List<XClusterConfig> xClusterConfigs =
        XClusterConfig.getByUniverseUuid(universe.getUniverseUUID());
    if (!xClusterConfigs.isEmpty()) {
      throw new PlatformServiceException(
          METHOD_NOT_ALLOWED,
          "Detach universe currently does not support universes with xcluster replication set up.");
    }

    // Validate that universe is in a healthy state, not currently updating, or paused.
    if (universe.getUniverseDetails().updateInProgress
        || !universe.getUniverseDetails().updateSucceeded
        || universe.getUniverseDetails().universePaused) {
      throw new PlatformServiceException(
          BAD_REQUEST,
          String.format(
              "Detach universe is not allowed if universe is currently updating, unhealthy, "
                  + "or in paused state. UpdateInProgress = %b, UpdateSucceeded = %b, "
                  + "UniversePaused = %b",
              universe.getUniverseDetails().updateInProgress,
              universe.getUniverseDetails().updateSucceeded,
              universe.getUniverseDetails().universePaused));
    }

    // TODO: Replace this with lockAndFreezeUniverseForUpdate
    universe = Util.lockUniverse(universe);
    AttachDetachSpec attachDetachSpec;
    InputStream is;
    try {
      List<PriceComponent> priceComponents = PriceComponent.findByProvider(provider);

      Map<UUID, ImageBundle> imageBundles = new HashMap<>();
      UniverseDefinitionTaskParams universeDetails = universe.getUniverseDetails();
      for (UniverseDefinitionTaskParams.Cluster cluster : universeDetails.clusters) {
        for (UUID imageBundleUUID : cluster.userIntent.getAllImageBundles()) {
          ImageBundle imageBundle = ImageBundle.get(imageBundleUUID);
          if (imageBundle != null && !imageBundles.containsKey(imageBundleUUID)) {
            imageBundles.put(imageBundleUUID, imageBundle);
          }
        }
      }
      if (imageBundles.isEmpty()) {
        for (UUID providerUUID :
            universeDetails.getPrimaryCluster().userIntent.getAllProviderUUIDs()) {
          List<ImageBundle> defaultBundles = ImageBundle.getDefaultForProvider(providerUUID);
          for (ImageBundle defaultBundle : defaultBundles) {
            imageBundles.put(defaultBundle.getUuid(), defaultBundle);
          }
        }
      }

      List<CertificateInfo> certificateInfoList = CertificateInfo.getCertificateInfoList(universe);

      List<KmsHistory> kmsHistoryList =
          EncryptionAtRestUtil.getAllUniverseKeys(universe.getUniverseUUID());
      kmsHistoryList.sort((h1, h2) -> h1.getTimestamp().compareTo(h2.getTimestamp()));
      List<KmsConfig> kmsConfigs =
          kmsHistoryList.stream()
              .map(KmsHistory::getConfigUuid)
              .distinct()
              .map(KmsConfig::get)
              .collect(Collectors.toList());

      List<Backup> backups =
          Backup.fetchByUniverseUUID(customer.getUuid(), universe.getUniverseUUID());
      List<Schedule> schedules =
          Schedule.getAllSchedulesByOwnerUUIDAndType(
              universe.getUniverseUUID(), TaskType.CreateBackup);
      List<CustomerConfig> customerConfigs =
          backups.stream()
              .map(Backup::getStorageConfigUUID)
              .distinct()
              .map(CustomerConfig::get)
              .collect(Collectors.toList());

      // Non-local releases will not be populated by importLocalReleases, so we need to add it
      // ourselves.
      ReleaseContainer release =
          releaseManager.getReleaseByVersion(
              universe.getUniverseDetails().getPrimaryCluster().userIntent.ybSoftwareVersion);
      if (release != null && release.hasLocalRelease()) {
        release = null;
      }
      if (release != null) {
        release.setArtifactMatchingArchitecture(universe.getUniverseDetails().arch);
      }

      List<NodeInstance> nodeInstances = NodeInstance.listByUniverse(universe.getUniverseUUID());

      String storagePath = AppConfigHelper.getStoragePath();
      String releasesPath = confGetter.getStaticConf().getString(RELEASES_PATH);

      PlatformPaths platformPaths =
          PlatformPaths.builder().storagePath(storagePath).releasesPath(releasesPath).build();

      attachDetachSpec =
          AttachDetachSpec.builder()
              .universe(universe)
              .universeConfig(universe.getConfig())
              .provider(provider)
              .instanceTypes(instanceTypes)
              .priceComponents(priceComponents)
              .imageBundles(imageBundles)
              .certificateInfoList(certificateInfoList)
              .nodeInstances(nodeInstances)
              .kmsHistoryList(kmsHistoryList)
              .kmsConfigs(kmsConfigs)
              .schedules(schedules)
              .backups(backups)
              .customerConfigs(customerConfigs)
              .ybReleaseMetadata(release != null ? release.toImportExportRelease() : null)
              .yugawareProperty(Json.toJson(YugawareProperty.getAll()))
              .oldPlatformPaths(platformPaths)
              .skipReleases(detachUniverseSpec.getSkipReleases())
              .build();

      is = attachDetachSpec.exportSpec();
      detachDbFromYBA(universe);
      setUniverseDetachedState(universe, true);
    } catch (Exception e) {
      // Unlock the universe if error is thrown to return universe back to original state.
      // TODO: Replace this with unlockUniverseForUpdate
      Util.unlockUniverse(universe);
      throw e;
    }
    return is;
  }

  public void attachUniverse(
      Request request, UUID customerUUID, UUID universeUUID, AttachUniverseSpec attachUniverseSpec)
      throws IOException {
    checkAttachDetachEnabled();
    Customer customer = Customer.getOrNotFound(customerUUID);

    if (attachUniverseSpec == null || attachUniverseSpec.getDownloadedSpecFile() == null) {
      throw new PlatformServiceException(BAD_REQUEST, "Failed to get downloaded spec file");
    }

    if (Universe.maybeGet(universeUUID).isPresent()) {
      throw new PlatformServiceException(
          BAD_REQUEST,
          String.format("Universe with uuid %s already exists", universeUUID.toString()));
    }

    String storagePath = AppConfigHelper.getStoragePath();
    String releasesPath = confGetter.getStaticConf().getString(RELEASES_PATH);

    PlatformPaths platformPaths =
        PlatformPaths.builder().storagePath(storagePath).releasesPath(releasesPath).build();

    AttachDetachSpec attachDetachSpec =
        AttachDetachSpec.importSpec(
            attachUniverseSpec.getDownloadedSpecFile().getRef().path(), platformPaths, customer);

    // Validate DB version supports attach/detach
    String dbVersion =
        attachDetachSpec
            .getUniverse()
            .getUniverseDetails()
            .getPrimaryCluster()
            .userIntent
            .ybSoftwareVersion;
    validateUniverseVersionForAttachDetach(dbVersion);

    validateProviderCompatibility(attachDetachSpec.getProvider());
    // Software (platform) version of dest, check with source version. Should be same
    String destVersion =
        StringUtils.substringBefore(
            String.valueOf(
                configHelper.getConfig(ConfigHelper.ConfigType.SoftwareVersion).get("version")),
            "-");
    String rawSourceVersion = attachDetachSpec.resolveSourceYbaSoftwareVersionForAttach();
    if (StringUtils.isBlank(rawSourceVersion)) {
      log.warn(
          "Could not determine source YBA software version from attach bundle yugaware_property"
              + " (SoftwareVersion or YugawareMetadata); cannot validate platform version match.");
    } else {
      String srcVersion = StringUtils.substringBefore(rawSourceVersion, "-");
      if (!srcVersion.equalsIgnoreCase(destVersion)) {
        throw new PlatformServiceException(
            BAD_REQUEST,
            "Software versions do not match, please attach to a platform with software version: "
                + srcVersion
                + ", current YBA version: "
                + destVersion);
      }
    }
    attachDetachSpec.save(
        platformPaths, releaseManager, swamperHelper, configHelper, ysqlQueryExecutor, confGetter);
  }

  public void deleteAttachDetachMetadata(Request request, UUID customerUUID, UUID universeUUID)
      throws IOException {
    checkAttachDetachEnabled();
    Customer customer = Customer.getOrNotFound(customerUUID);
    Universe universe = Universe.getOrBadRequest(universeUUID, customer);

    // Validate DB version supports attach/detach
    String dbVersion =
        universe.getUniverseDetails().getPrimaryCluster().userIntent.ybSoftwareVersion;
    validateUniverseVersionForAttachDetach(dbVersion);

    // Delete metadata is allowed if universe is detached, or if this YBA instance is not the
    // universe owner (i.e. universe is attached elsewhere). The ownership check queries the
    // universe over YSQL, so it runs before the transaction.
    if (universe.getUniverseDetails().universeDetached
        || !Util.isUniverseOwner(universe, configHelper, ysqlQueryExecutor, confGetter)) {
      deleteUniverseMetadata(customer, universe);
    } else {
      throw new PlatformServiceException(
          BAD_REQUEST,
          "Cannot delete metadata for a universe that is owned by this YBA instance and is in a"
              + " healthy state. The universe must be detached or owned by another YBA"
              + " to allow metadata deletion.");
    }
  }

  /** Deletes the universe with its backup schedules and node instances, all or nothing. */
  @Transactional
  private void deleteUniverseMetadata(Customer customer, Universe universe) {
    UUID universeUUID = universe.getUniverseUUID();
    List<Schedule> schedules =
        Schedule.getAllSchedulesByOwnerUUIDAndType(universeUUID, TaskType.CreateBackup);
    for (Schedule schedule : schedules) {
      log.info("Deleting schedule: {}... of universe: {}", schedule, universeUUID);
      schedule.delete();
    }

    List<NodeInstance> nodeInstances = NodeInstance.listByUniverse(universeUUID);
    for (NodeInstance nodeInstance : nodeInstances) {
      log.info("Deleting node instance: {}", nodeInstance);
      nodeInstance.delete();
    }
    Universe.delete(universeUUID);
    metricService.markSourceRemoved(customer.getUuid(), universeUUID);
  }

  // Not @Transactional: the owner check and the owner update are YSQL calls to the universe, which
  // must not run while a YBA DB transaction is open, and a YBA DB rollback can't undo them anyway.
  // Each Universe.saveDetails below commits on its own.
  public void rollbackDetachUniverse(
      Request request, UUID customerUUID, UUID universeUUID, Boolean isForceRollback)
      throws IOException {
    checkAttachDetachEnabled();
    Customer customer = Customer.getOrNotFound(customerUUID);
    Universe universe = Universe.getOrBadRequest(universeUUID, customer);

    String dbVersion =
        universe.getUniverseDetails().getPrimaryCluster().userIntent.ybSoftwareVersion;
    validateUniverseVersionForAttachDetach(dbVersion);

    UUID currentYwUuid = configHelper.getYugawareUUID();
    if (currentYwUuid == null) {
      throw new PlatformServiceException(
          INTERNAL_SERVER_ERROR, "Current YugabyteDB Anywhere UUID not found");
    }

    UUID storedYwUuid = Util.getStoredYwUuid(universe, ysqlQueryExecutor, confGetter);

    boolean forceRollback = Boolean.TRUE.equals(isForceRollback);

    if (!forceRollback) {
      if (!universe.getUniverseDetails().universeDetached) {
        throw new PlatformServiceException(
            BAD_REQUEST,
            "Universe is not in detached state. Cannot rollback detach for a universe that is not"
                + " detached. Use isForceRollback=true to override this check.");
      }

      if (storedYwUuid == null) {
        throw new PlatformServiceException(
            BAD_REQUEST,
            "Cannot determine universe owner (YSQL not available). Since ownership cannot be"
                + " checked, this operation could allow multiple YBAs to control same universe."
                + " Proceed with caution and use isForceRollback=true to rollback anyway.");
      }

      if (!storedYwUuid.equals(AttachDetachSpec.DETACHED_UNIVERSE_UUID)) {
        throw new PlatformServiceException(
            BAD_REQUEST,
            String.format(
                "Universe owner is not DETACHED_UNIVERSE_UUID (current owner: %s). "
                    + "Cannot rollback detach for a universe that already has an owner. "
                    + "Use isForceRollback=true to override this check.",
                storedYwUuid));
      }
    }

    log.info(
        "Rolling back detach for universe {} (isForceRollback={}). Resetting universeDetached to"
            + " false and updating owner to {}",
        universe.getName(),
        forceRollback,
        currentYwUuid);

    try {
      universe = setUniverseDetachedState(universe, false);

      if (storedYwUuid != null) {
        updateYwUuidInConsistencyTable(universe, currentYwUuid, Util.getYwHostnameOrIP());
      }

      log.info("Successfully rolled back detach for universe {}", universe.getName());
    } finally {
      universe = Util.unlockUniverse(universe);
    }
  }

  private void validateProviderCompatibility(Provider sourceProvider) {
    if (sourceProvider.getCloudCode() == Common.CloudType.kubernetes) {
      if (!KubernetesEnvironmentVariables.isYbaRunningInKubernetes()) {
        throw new PlatformServiceException(
            BAD_REQUEST,
            "Cannot attach Kubernetes universe to this YBA. Kubernetes universes can only be"
                + " attached to Kubernetes-based YBA installations.");
      }

      if (isAutoProvider(sourceProvider)) {
        boolean allowAutoProviderToK8sPlatform =
            confGetter.getGlobalConf(GlobalConfKeys.allowAutoProviderToK8sPlatform);

        if (!allowAutoProviderToK8sPlatform) {
          throw new PlatformServiceException(
              BAD_REQUEST,
              "Cannot attach Kubernetes universe with auto-provider to this YBA. To allow this"
                  + " operation, set the runtime flag"
                  + " 'yb.attach_detach.allow_auto_provider_to_k8s_platform' to true. Note that"
                  + " you must only attach auto-provider universe to Kubernetes-based YBA if the"
                  + " destination and source YBA exist on the same Kubernetes cluster");
        }
      }
    }
  }

  // Determine if provider is auto-configured (k8s only). Auto providers automatically inherit their
  // configuration from the K8s cluster where YBA is deployed. Hence, auto providers should lack a
  // KUBECONFIG
  private boolean isAutoProvider(Provider provider) {
    return provider.getCloudCode() == Common.CloudType.kubernetes && !hasKubeConfig(provider);
  }

  private boolean hasKubeConfig(Provider provider) {
    Map<String, String> providerConfig = CloudInfoInterface.fetchEnvVars(provider);
    KubernetesInfo kubernetesInfo = CloudInfoInterface.get(provider);

    return providerConfig.containsKey("KUBECONFIG_NAME") || kubernetesInfo.getKubeConfig() != null;
  }

  private void checkAttachDetachEnabled() {
    boolean attachDetachEnabled = confGetter.getGlobalConf(GlobalConfKeys.attachDetachEnabled);
    if (!attachDetachEnabled) {
      throw new PlatformServiceException(
          BAD_REQUEST,
          "Attach/Detach feature is not enabled. Please set the runtime flag"
              + " 'yb.attach_detach.enabled' to true.");
    }
  }

  private void validateUniverseVersionForAttachDetach(String dbVersion) {
    if (Util.compareYBVersions(
            dbVersion, "2024.2.0.0-b1", "2.23.1.0-b29", true /* suppressFormatError */)
        < 0) {
      throw new PlatformServiceException(
          BAD_REQUEST,
          String.format(
              "Universe DB version %s does not support attach/detach operations. "
                  + "Minimum required version is 2024.2.0.0-b1 (stable) or 2.23.1.0-b29 (preview).",
              dbVersion));
    }
  }

  private Universe setUniverseDetachedState(Universe universe, boolean detached) {
    UniverseUpdater updater =
        u -> {
          UniverseDefinitionTaskParams universeDetails = u.getUniverseDetails();
          universeDetails.universeDetached = detached;
          u.setUniverseDetails(universeDetails);
        };
    return Universe.saveDetails(universe.getUniverseUUID(), updater, false);
  }

  private void detachDbFromYBA(Universe universe) {
    updateYwUuidInConsistencyTable(
        universe, AttachDetachSpec.DETACHED_UNIVERSE_UUID, AttachDetachSpec.DETACHED_HOST);
  }

  private void updateYwUuidInConsistencyTable(
      Universe universe, UUID targetYwUuid, String targetYwHost) {
    try {
      NodeDetails node = CommonUtils.getServerToRunYsqlQuery(universe, true);

      String updateQuery =
          String.format(
              "UPDATE %s SET yw_uuid = '%s', yw_host = '%s' WHERE seq_num = (SELECT MAX(seq_num)"
                  + " FROM %s)",
              Util.CONSISTENCY_CHECK_TABLE_NAME,
              targetYwUuid.toString(),
              targetYwHost,
              Util.CONSISTENCY_CHECK_TABLE_NAME);

      RunQueryFormData runQueryFormData = new RunQueryFormData();
      runQueryFormData.setDbName(Util.SYSTEM_PLATFORM_DB);
      runQueryFormData.setQuery(updateQuery);

      JsonNode ysqlResponse =
          ysqlQueryExecutor.executeQueryInNodeShell(
              universe,
              runQueryFormData,
              node,
              confGetter.getConfForScope(universe, UniverseConfKeys.ysqlConsistencyTimeoutSecs));

      if (ysqlResponse != null && ysqlResponse.has("error")) {
        throw new PlatformServiceException(
            INTERNAL_SERVER_ERROR,
            String.format(
                "Error while updating YW UUID in consistency check table: %s",
                ysqlResponse.get("error").asText()));
      }
      log.info(
          "Updated YW UUID to {} and YW host to '{}' in consistency check table for universe: {}",
          targetYwUuid,
          targetYwHost,
          universe.getName());
    } catch (IllegalStateException e) {
      log.error(
          "Failed to find valid tserver to update YW UUID for universe {}: {}",
          universe.getName(),
          e);
      throw new PlatformServiceException(
          INTERNAL_SERVER_ERROR,
          String.format(
              "Failed to find valid tserver to update YW UUID for universe %s: %s",
              universe.getName(), e.getMessage()));
    } catch (Exception e) {
      log.error("Error updating YW UUID for universe {}: {}", universe.getName(), e);
      throw new PlatformServiceException(
          INTERNAL_SERVER_ERROR,
          String.format(
              "Failed to update YW UUID for universe %s: %s", universe.getName(), e.getMessage()));
    }
  }

  public api.v2.models.UniverseResourceDetails getUniverseResources(
      Request request, UUID cUUID, UniverseCreateSpec universeSpec) throws JsonProcessingException {
    Customer customer = Customer.getOrNotFound(cUUID);
    UniverseDefinitionTaskParams v1DefnParams = configureUniverse(request, customer, universeSpec);
    UniverseResourceDetails v1UniverseResourceDetails =
        universeInfoHandler.getUniverseResources(customer, v1DefnParams);
    // map to v2 UniverseResourceDetails
    api.v2.models.UniverseResourceDetails v2Response =
        UniverseResourceDetailsMapper.INSTANCE.toV2UniverseResourceDetails(
            v1UniverseResourceDetails);
    if (log.isTraceEnabled()) {
      log.trace("Got Universe resource details {}", prettyPrint(v2Response));
    }
    return v2Response;
  }

  public api.v2.models.UniverseResourcesPerProvider getUniverseResourcesPerProvider(
      Request request, UUID cUUID, UniverseCreateSpec universeSpec) throws JsonProcessingException {
    Customer customer = Customer.getOrNotFound(cUUID);
    UniverseDefinitionTaskParams v1DefnParams = configureUniverse(request, customer, universeSpec);
    Map<UUID, UniverseResourceDetails> perProvider =
        universeInfoHandler.getUniverseResourcesPerProvider(customer, v1DefnParams, null);
    api.v2.models.UniverseResourcesPerProvider response =
        new api.v2.models.UniverseResourcesPerProvider();
    perProvider.forEach(
        (providerUUID, details) ->
            response.putResourcesPerProviderItem(
                providerUUID.toString(),
                UniverseResourceDetailsMapper.INSTANCE.toV2UniverseResourceDetails(details)));
    if (log.isTraceEnabled()) {
      log.trace("Got per-provider Universe resource details {}", prettyPrint(response));
    }
    return response;
  }

  private UniverseDefinitionTaskParams configureUniverse(
      Request request, Customer customer, UniverseCreateSpec universeSpec) {
    log.info("Get Universe resource details with v2 spec: {}", prettyPrint(universeSpec));
    checkCreateSpecProviders(customer.getUuid(), universeSpec);
    // map universeSpec to v1 universe details
    UniverseDefinitionTaskParams v1DefnParams =
        UniverseDefinitionTaskParamsMapper.INSTANCE.toV1UniverseDefinitionTaskParamsFromCreateSpec(
            universeSpec);
    checkKubernetesReadReplicas(
        v1DefnParams.getPrimaryCluster(), v1DefnParams.getReadOnlyClusters());
    log.debug("Get Universe resource details translated to v1 spec: {}", prettyPrint(v1DefnParams));
    UniverseConfigureTaskParams v1Params =
        UniverseDefinitionTaskParamsMapper.INSTANCE.toUniverseConfigureTaskParams(
            v1DefnParams, request);
    Util.convertOldSchemaToProviderSpecificationsForV2(confGetter, v1Params);

    v1Params.clusterOperation = UniverseConfigureTaskParams.ClusterOperationType.CREATE;
    v1Params.currentClusterType = ClusterType.PRIMARY;
    boolean primaryUsesPartitions = usePartitionsPath(ClusterType.PRIMARY, v1Params);
    v1Params.newUI = primaryUsesPartitions;
    if (primaryUsesPartitions) {
      dropDefaultRegion(v1Params, ClusterType.PRIMARY);
    }

    universeCRUDHandler.configure(customer, v1Params);

    if (v1Params.clusters.stream().anyMatch(cluster -> cluster.clusterType == ClusterType.ASYNC)) {
      v1Params.currentClusterType = ClusterType.ASYNC;
      prepareReadReplicas(v1Params, primaryUsesPartitions);

      universeCRUDHandler.configure(customer, v1Params);
    }
    return v1Params;
  }

  public void precheckOperatorImportUniverse(
      Request request, UUID cUUID, UUID uniUUID, UniverseOperatorImportReq req) {
    Customer customer = Customer.getOrNotFound(cUUID);
    Universe universe = Universe.getOrBadRequest(uniUUID, customer);

    // validate the universe is kubernetes
    if (!Util.isKubernetesBasedUniverse(universe)) {
      log.error(
          "Universe {} is not a Kubernetes universe, cannot migrate to operator",
          universe.getName());
      throw new PlatformServiceException(BAD_REQUEST, "Universe is not a Kubernetes universe");
    }
    if (!confGetter.getGlobalConf(GlobalConfKeys.KubernetesOperatorEnabled)) {
      log.error("Operator is not enabled, cannot migrate universe {}", universe.getName());
      throw new PlatformServiceException(
          BAD_REQUEST,
          "Operator is not enabled. Please enable the runtime config"
              + " 'yb.kubernetes.operator.enabled' and restart YBA");
    }

    // Check if the namespace is the same as the operator namespace if it is set
    boolean migrateNamespaceSet = req.getNamespace() != null && !req.getNamespace().isEmpty();
    String operatorNamespace = confGetter.getGlobalConf(GlobalConfKeys.KubernetesOperatorNamespace);
    boolean operatorNamespaceSet = operatorNamespace != null && !operatorNamespace.isEmpty();
    if (migrateNamespaceSet
        && operatorNamespaceSet
        && !req.getNamespace().equals(operatorNamespace)) {
      log.error(
          "Namespace {} is not the same as the operator namespace {}",
          req.getNamespace(),
          operatorNamespace);
      throw new PlatformServiceException(
          BAD_REQUEST,
          "Namespace is not the same as the operator namespace. Please set the namespace to the"
              + " same as the operator namespace");
    }

    // XCluster is not supported by operator
    if (!XClusterConfig.getByUniverseUuid(universe.getUniverseUUID()).isEmpty()) {
      log.error("Universe {} has xClusterInfo set, cannot migrate to operator", universe.getName());
      throw new PlatformServiceException(
          BAD_REQUEST, "Cannot migrate universes in an xcluster setup.");
    }

    // AZ Level overrides are not supported by operator
    Map<String, String> azOverrides =
        universe.getUniverseDetails().getPrimaryCluster().userIntent.azOverrides;
    if (azOverrides != null && azOverrides.size() > 0) {
      log.error(
          "Universe {} has AZ level overrides set, cannot migrate to operator", universe.getName());
      throw new PlatformServiceException(
          BAD_REQUEST, "Cannot migrate universes with AZ level overrides.");
    }

    // Encryption at rest is migrated as a KMSConfig CR, which only covers some KMS providers.
    // Checking here keeps an unsupported one from failing the import halfway through.
    UUID kmsConfigUUID = OperatorUtils.getUniverseKmsConfigUuid(universe);
    KmsConfig kmsConfig = kmsConfigUUID == null ? null : KmsConfig.get(kmsConfigUUID);
    if (kmsConfig != null
        && !OperatorUtils.SUPPORTED_KMS_PROVIDERS.contains(kmsConfig.getKeyProvider())) {
      log.error(
          "Universe {} uses a {} KMS config, cannot migrate to operator",
          universe.getName(),
          kmsConfig.getKeyProvider());
      throw new PlatformServiceException(
          BAD_REQUEST,
          String.format(
              "Cannot migrate universes using a %s KMS config, it is not supported by the"
                  + " operator.",
              kmsConfig.getKeyProvider()));
    }

    // Throws for a per-AZ gflags entry the operator can't resolve by AZ code. Checking here keeps
    // it from failing the import halfway through.
    UniverseImporter.getPerAZGFlagsByAzCode(universe);
    log.info("Universe {} precheck for operator import success", universe.getName());
  }

  public YBATask operatorImportUniverse(
      Request request, UUID cUUID, UUID uniUUID, UniverseOperatorImportReq req) {
    Customer customer = Customer.getOrNotFound(cUUID);
    Universe universe = Universe.getOrBadRequest(uniUUID, customer);
    precheckOperatorImportUniverse(request, cUUID, uniUUID, req);
    OperatorImportUniverse.Params params = new OperatorImportUniverse.Params();
    params.setUniverseUUID(uniUUID);
    params.namespace = req.getNamespace();
    UUID taskUuid = commissioner.submit(TaskType.OperatorImportUniverse, params);
    CustomerTask.create(
        customer,
        uniUUID,
        taskUuid,
        CustomerTask.TargetType.Universe,
        CustomerTask.TaskType.OperatorImport,
        universe.getName());
    YBATask ybaTask = new YBATask().taskUuid(taskUuid).resourceUuid(universe.getUniverseUUID());
    return ybaTask;
  }

  /**
   * Enables (or disables) cross-cloud federated IAM on an existing universe, retroactively
   * configuring all current nodes. On enable, prechecks that the universe's provider has federated
   * IAM enabled with an audience set.
   */
  public YBATask manageCrossCloudFederation(
      Request request, UUID cUUID, UUID uniUUID, UniverseCrossCloudFederationSpec spec) {
    Customer customer = Customer.getOrNotFound(cUUID);
    Universe universe = Universe.getOrBadRequest(uniUUID, customer);
    boolean enabled = spec != null && Boolean.TRUE.equals(spec.getEnabled());
    if (enabled) {
      UniverseDefinitionTaskParams.Cluster primary =
          universe.getUniverseDetails().getPrimaryCluster();
      Provider provider =
          (primary != null && primary.userIntent != null)
              ? Provider.getOrBadRequest(UUID.fromString(primary.userIntent.provider))
              : null;
      if (provider == null
          || CloudInfoInterface.getCrossCloudFederationTargets(provider).isEmpty()) {
        throw new PlatformServiceException(
            BAD_REQUEST,
            "Enable federated IAM and set the audience on this universe's provider before enabling"
                + " it on the universe.");
      }
      if (primary.userIntent.isMulticloudSupport()) {
        throw new PlatformServiceException(
            BAD_REQUEST, CrossCloudFederationTarget.MULTICLOUD_UNSUPPORTED_ERROR);
      }
    }
    ManageCrossCloudFederationUniverse.Params params =
        new ManageCrossCloudFederationUniverse.Params();
    params.setUniverseUUID(uniUUID);
    params.enabled = enabled;
    UUID taskUuid = commissioner.submit(TaskType.ManageCrossCloudFederationUniverse, params);
    CustomerTask.create(
        customer,
        uniUUID,
        taskUuid,
        CustomerTask.TargetType.Universe,
        CustomerTask.TaskType.ManageCrossCloudFederation,
        universe.getName());
    return new YBATask().taskUuid(taskUuid).resourceUuid(universe.getUniverseUUID());
  }

  /**
   * Runs a script on selected nodes in a universe and returns the results.
   *
   * @param request The HTTP request
   * @param cUUID Customer UUID
   * @param uniUUID Universe UUID
   * @param runScriptRequest The request containing script options and node selection
   * @return RunScriptResponse with execution results from all targeted nodes
   */
  public RunScriptResponse runScript(
      Request request, UUID cUUID, UUID uniUUID, RunScriptRequest runScriptRequest) {
    localhostChecker.checkLocalhost(request);
    Customer customer = Customer.getOrNotFound(cUUID);
    Universe universe = Universe.getOrBadRequest(uniUUID, customer);

    // Check if the feature is enabled
    boolean nodeScriptEnabled =
        confGetter.getConfForScope(universe, UniverseConfKeys.nodeScriptEnabled);
    if (!nodeScriptEnabled) {
      throw new PlatformServiceException(
          BAD_REQUEST,
          "Node script execution API is not enabled for this universe. "
              + "Please set the runtime config 'yb.node_script.enabled' to true.");
    }

    // Validate request
    ScriptOptions scriptOptions = runScriptRequest.getScriptOptions();
    if (scriptOptions == null) {
      throw new PlatformServiceException(BAD_REQUEST, "script_options is required");
    }

    String scriptContent = scriptOptions.getScriptContent();
    String scriptFile = scriptOptions.getScriptFile();

    if (StringUtils.isBlank(scriptContent) && StringUtils.isBlank(scriptFile)) {
      throw new PlatformServiceException(
          BAD_REQUEST, "Either script_content or script_file must be provided");
    }

    if (StringUtils.isNotBlank(scriptContent) && StringUtils.isNotBlank(scriptFile)) {
      throw new PlatformServiceException(
          BAD_REQUEST, "Only one of script_content or script_file should be provided");
    }

    // If script_file is provided, validate it exists and read the content for auditing
    String scriptFileContents = null;
    if (StringUtils.isNotBlank(scriptFile)) {
      File file = new File(scriptFile);
      if (!file.exists()) {
        throw new PlatformServiceException(
            BAD_REQUEST, String.format("Script file not found: %s", scriptFile));
      }
      if (!file.canRead()) {
        throw new PlatformServiceException(
            BAD_REQUEST, String.format("Script file is not readable: %s", scriptFile));
      }
      double fileSizeMB = file.length() / (1024.0 * 1024.0);
      log.info("Script file {} size: {} MB", scriptFile, String.format("%.2f", fileSizeMB));
      // Limit file size to avoid memory issues during auditing (default 1MB)
      long maxFileSizeBytes =
          scriptOptions.getMaxScriptFileSizeBytes() != null
              ? scriptOptions.getMaxScriptFileSizeBytes()
              : DEFAULT_MAX_SCRIPT_FILE_SIZE_BYTES;
      if (file.length() > maxFileSizeBytes) {
        log.warn(
            "Script file {} exceeds max size ({} bytes), skipping content capture for auditing",
            scriptFile,
            maxFileSizeBytes);
      } else {
        try {
          scriptFileContents = Files.readString(file.toPath());
        } catch (Exception e) {
          throw new PlatformServiceException(
              BAD_REQUEST, String.format("Failed to read script file: %s", scriptFile));
        }
      }
    }

    // Build script params
    long timeoutSecs =
        scriptOptions.getTimeoutSecs() != null ? scriptOptions.getTimeoutSecs() : 60L;
    String linuxUser = scriptOptions.getLinuxUser();
    NodeScriptRunner.ScriptParams scriptParams =
        NodeScriptRunner.ScriptParams.builder()
            .scriptContent(scriptContent)
            .scriptFile(scriptFile)
            .params(scriptOptions.getParams())
            .timeoutSecs(timeoutSecs)
            .linuxUser(linuxUser)
            .build();

    // Build node filter (validates that requested node_names exist in the universe)
    NodeScriptRunner.NodeFilter nodeFilter = buildNodeFilter(universe, runScriptRequest.getNodes());

    // Execute via service
    NodeScriptRunner.ExecutionResult result =
        nodeScriptRunner.runScript(universe, scriptParams, nodeFilter);

    if (result.getTotalNodes() == 0) {
      throw new PlatformServiceException(
          BAD_REQUEST, "No nodes found matching the selection criteria");
    }

    // Map to API response
    Map<String, NodeScriptResult> nodeResults = new LinkedHashMap<>();
    for (Map.Entry<String, NodeScriptRunner.NodeResult> entry :
        result.getNodeResults().entrySet()) {
      NodeScriptRunner.NodeResult nr = entry.getValue();
      nodeResults.put(
          entry.getKey(),
          new NodeScriptResult()
              .nodeName(nr.getNodeName())
              .nodeAddress(nr.getNodeAddress())
              .exitCode(nr.getExitCode())
              .stdout(nr.getStdout())
              .stderr(nr.getStderr())
              .executionTimeMs(nr.getExecutionTimeMs())
              .success(nr.isSuccess())
              .errorMessage(nr.getErrorMessage()));
    }

    ExecutionSummary summary =
        new ExecutionSummary()
            .totalNodes(result.getTotalNodes())
            .successfulNodes(result.getSuccessfulNodes())
            .failedNodes(result.getFailedNodes())
            .totalExecutionTimeMs(result.getTotalExecutionTimeMs())
            .allSucceeded(result.isAllSucceeded());

    // Create audit entry with the script details including file contents if applicable
    JsonNode additionalDetails = null;
    if (scriptFileContents != null) {
      additionalDetails = Json.newObject().put("script_file_contents", scriptFileContents);
    }
    auditService()
        .createAuditEntryWithReqBody(
            request,
            Audit.TargetType.Universe,
            uniUUID.toString(),
            Audit.ActionType.RunScript,
            Json.toJson(runScriptRequest),
            null /* taskUUID - this is a synchronous operation */,
            additionalDetails);

    return new RunScriptResponse().summary(summary).results(nodeResults);
  }

  /**
   * Create a file collection from database nodes in a universe.
   *
   * <p>This API is restricted to localhost access only for security.
   */
  public CollectFilesResponse createFileCollection(
      Request request, UUID cUUID, UUID uniUUID, CollectFilesRequest collectFilesRequest) {
    localhostChecker.checkLocalhost(request);
    Customer customer = Customer.getOrNotFound(cUUID);
    Universe universe = Universe.getOrBadRequest(uniUUID, customer);

    // Check if node script feature is enabled for this universe
    if (!confGetter.getConfForScope(universe, UniverseConfKeys.nodeScriptEnabled)) {
      throw new PlatformServiceException(
          BAD_REQUEST,
          "File collection is not enabled for this universe. "
              + "Set runtime config 'yb.node_script.enabled' to true.");
    }

    FileCollectionOptions collectionOptions = collectFilesRequest.getCollectionOptions();
    if (collectionOptions == null) {
      throw new PlatformServiceException(BAD_REQUEST, "collection_options is required");
    }

    // Validate that at least file_paths or directory_paths is provided
    boolean hasFilePaths = CollectionUtils.isNotEmpty(collectionOptions.getFilePaths());
    boolean hasDirPaths = CollectionUtils.isNotEmpty(collectionOptions.getDirectoryPaths());
    if (!hasFilePaths && !hasDirPaths) {
      throw new PlatformServiceException(
          BAD_REQUEST, "At least one of file_paths or directory_paths must be provided");
    }

    // Build collection params
    // Build collection params - use builder pattern with conditional setters
    // Defaults are defined in CollectionParams via @Builder.Default
    NodeFileCollector.CollectionParams.CollectionParamsBuilder paramsBuilder =
        NodeFileCollector.CollectionParams.builder()
            .filePaths(collectionOptions.getFilePaths())
            .directoryPaths(collectionOptions.getDirectoryPaths())
            .linuxUser(collectionOptions.getLinuxUser());

    if (collectionOptions.getMaxDepth() != null) {
      paramsBuilder.maxDepth(collectionOptions.getMaxDepth());
    }
    if (collectionOptions.getMaxFileSizeBytes() != null) {
      paramsBuilder.maxFileSizeBytes(collectionOptions.getMaxFileSizeBytes());
    }
    if (collectionOptions.getMaxTotalSizeBytes() != null) {
      paramsBuilder.maxTotalSizeBytes(collectionOptions.getMaxTotalSizeBytes());
    }
    if (collectionOptions.getTimeoutSecs() != null) {
      paramsBuilder.timeoutSecs(collectionOptions.getTimeoutSecs());
    }

    NodeFileCollector.CollectionParams collectionParams = paramsBuilder.build();

    NodeScriptRunner.NodeFilter nodeFilter =
        buildNodeFilter(universe, collectFilesRequest.getNodes());

    log.info(
        "Collecting files from universe {} with {} file paths, {} directory paths",
        uniUUID,
        hasFilePaths ? collectionOptions.getFilePaths().size() : 0,
        hasDirPaths ? collectionOptions.getDirectoryPaths().size() : 0);

    // Execute file collection - creates tar on remote nodes (no download to YBA)
    NodeFileCollector.CollectionResult result =
        nodeFileCollector.collectFiles(cUUID, universe, collectionParams, nodeFilter);

    // Convert to API response
    FileCollectionSummary summary =
        new FileCollectionSummary()
            .collectionUuid(result.getCollectionUuid())
            .totalNodes(result.getTotalNodes())
            .successfulNodes(result.getSuccessfulNodes())
            .failedNodes(result.getFailedNodes())
            .totalFilesCollected(result.getTotalFilesCollected())
            .totalFilesSkipped(result.getTotalFilesSkipped())
            .totalFilesFailed(result.getTotalFilesFailed())
            .totalBytesCollected(result.getTotalBytesCollected())
            .totalExecutionTimeMs(result.getTotalExecutionTimeMs())
            .allSucceeded(result.isAllSucceeded());

    Map<String, NodeFileCollectionResult> nodeResults = new LinkedHashMap<>();
    for (Map.Entry<String, NodeFileCollector.NodeResult> entry :
        result.getNodeResults().entrySet()) {
      NodeFileCollector.NodeResult nr = entry.getValue();

      List<CollectedFileResult> fileResults = new ArrayList<>();
      if (nr.getFiles() != null) {
        for (NodeFileCollector.FileResult fr : nr.getFiles()) {
          fileResults.add(
              new CollectedFileResult()
                  .remotePath(fr.getRemotePath())
                  .fileSizeBytes(fr.getFileSizeBytes())
                  .success(fr.isSuccess())
                  .errorMessage(fr.getErrorMessage())
                  .skipped(fr.isSkipped())
                  .skipReason(fr.getSkipReason()));
        }
      }

      nodeResults.put(
          entry.getKey(),
          new NodeFileCollectionResult()
              .nodeName(nr.getNodeName())
              .nodeAddress(nr.getNodeAddress())
              .success(nr.isSuccess())
              .filesCollected(nr.getFilesCollected())
              .filesSkipped(nr.getFilesSkipped())
              .filesFailed(nr.getFilesFailed())
              .totalBytesCollected(nr.getTotalBytesCollected())
              .executionTimeMs(nr.getExecutionTimeMs())
              .errorMessage(nr.getErrorMessage())
              .remoteTarPath(nr.getRemoteTarPath())
              .files(fileResults));
    }

    return new CollectFilesResponse().summary(summary).results(nodeResults);
  }

  /**
   * Download a file collection from database nodes and stream to client.
   *
   * <p>This API does NOT have localhost restriction by default. However, if cleanupDbNodesAfter is
   * true, localhost restriction applies since it modifies files on database nodes.
   *
   * @param cleanupDbNodesAfter If true, delete collected files from DB nodes after download
   *     (requires localhost access)
   */
  public InputStream downloadFileCollection(
      Request request, UUID cUUID, UUID uniUUID, UUID collectionUuid, Boolean cleanupDbNodesAfter) {
    Customer customer = Customer.getOrNotFound(cUUID);
    Universe universe = Universe.getOrBadRequest(uniUUID, customer);

    // If cleanup is requested, enforce localhost restriction
    if (Boolean.TRUE.equals(cleanupDbNodesAfter)) {
      localhostChecker.checkLocalhost(request);
    }

    // Check if node script feature is enabled for this universe
    if (!confGetter.getConfForScope(universe, UniverseConfKeys.nodeScriptEnabled)) {
      throw new PlatformServiceException(
          BAD_REQUEST,
          "File collection/download is not enabled for this universe. "
              + "Set runtime config 'yb.node_script.enabled' to true.");
    }

    log.info("Downloading collection {} from universe {}", collectionUuid, uniUUID);

    // Download files from nodes and stream to client
    InputStream stream = fileCollectionDownloader.downloadAsStream(collectionUuid, universe);

    // After successful download to YBA, cleanup DB nodes if requested
    // (files are already downloaded to YBA at this point, so safe to delete from nodes)
    if (Boolean.TRUE.equals(cleanupDbNodesAfter)) {
      log.info("Cleaning up DB node files for collection {} after download", collectionUuid);
      fileCollectionDownloader.cleanupCollection(
          collectionUuid, universe, true /* deleteFromDbNodes */, false /* deleteFromYba */);
    }

    return stream;
  }

  /** Get the filename for a file collection download. */
  public String getFileCollectionFileName(UUID collectionUuid) {
    return fileCollectionDownloader.getDownloadFileName(collectionUuid);
  }

  /**
   * Delete a file collection from database nodes and/or YBA local storage.
   *
   * <p>This API has localhost restriction - can only be called from the YBA server itself.
   *
   * @param deleteFromDbNodes Whether to delete tar files from DB nodes (default: true)
   * @param deleteFromYba Whether to delete downloaded files from YBA local storage (default: true)
   */
  public int deleteFileCollection(
      Request request,
      UUID cUUID,
      UUID uniUUID,
      UUID collectionUuid,
      boolean deleteFromDbNodes,
      boolean deleteFromYba) {
    Customer customer = Customer.getOrNotFound(cUUID);
    Universe universe = Universe.getOrBadRequest(uniUUID, customer);

    // Localhost restriction - same as collect-files
    localhostChecker.checkLocalhost(request);

    // Check if node script feature is enabled for this universe
    if (!confGetter.getConfForScope(universe, UniverseConfKeys.nodeScriptEnabled)) {
      throw new PlatformServiceException(
          BAD_REQUEST,
          "File collection/cleanup is not enabled for this universe. "
              + "Set runtime config 'yb.node_script.enabled' to true.");
    }

    log.info(
        "Deleting collection {} from universe {} (DB nodes: {}, YBA: {})",
        collectionUuid,
        uniUUID,
        deleteFromDbNodes,
        deleteFromYba);

    return fileCollectionDownloader.cleanupCollection(
        collectionUuid, universe, deleteFromDbNodes, deleteFromYba);
  }

  public YBAValidationResponse validateKubernetesOverrides(
      Request request, UUID cUUID, UniverseValidateKubernetesOverrides spec)
      throws JsonProcessingException {
    Set<String> errors =
        kubernetesOverridesHandler.validateKubernetesOverrides(
            spec.getYbSoftwareVersion(),
            spec.getNodePrefix(),
            ClusterMapper.INSTANCE.toV1PlacementInfo(spec.getPlacementSpec()),
            spec.getIsReadonlyCluster(),
            spec.getOverrides(),
            spec.getAzOverrides());
    YBAValidationResponse response = new YBAValidationResponse();
    errors.forEach(response::addErrorsItem);
    return response;
  }

  /**
   * Helper method to convert NodeSelection API model to NodeScriptRunner.NodeFilter. Reused by both
   * runScript and collectFiles handlers.
   */
  private NodeScriptRunner.NodeFilter buildNodeFilter(
      Universe universe, NodeSelection nodeSelection) {
    if (nodeSelection == null) {
      return null;
    }
    if (Boolean.TRUE.equals(nodeSelection.getMastersOnly())
        && Boolean.TRUE.equals(nodeSelection.getTserversOnly())) {
      throw new PlatformServiceException(
          BAD_REQUEST, "masters_only and tservers_only cannot both be true");
    }
    validateRequestedNodeNames(universe, nodeSelection.getNodeNames());
    int maxParallelNodes =
        nodeSelection.getMaxParallelNodes() != null
            ? nodeSelection.getMaxParallelNodes()
            : DEFAULT_MAX_PARALLEL_NODES;
    return NodeScriptRunner.NodeFilter.builder()
        .nodeNames(nodeSelection.getNodeNames())
        .clusterUuid(nodeSelection.getClusterUuid())
        .mastersOnly(nodeSelection.getMastersOnly())
        .tserversOnly(nodeSelection.getTserversOnly())
        .maxParallelNodes(maxParallelNodes)
        .build();
  }

  private void validateRequestedNodeNames(Universe universe, List<String> requestedNodeNames) {
    if (CollectionUtils.isEmpty(requestedNodeNames)) {
      return;
    }
    Set<String> universeNodeNames =
        universe.getUniverseDetails().nodeDetailsSet.stream()
            .map(n -> n.nodeName)
            .collect(Collectors.toSet());
    List<String> unmatchedNodeNames =
        requestedNodeNames.stream()
            .filter(name -> !universeNodeNames.contains(name))
            .distinct()
            .collect(Collectors.toList());
    if (!unmatchedNodeNames.isEmpty()) {
      throw new PlatformServiceException(
          BAD_REQUEST,
          String.format(
              "The following node_names were not found in universe %s: %s",
              universe.getUniverseUUID(), unmatchedNodeNames));
    }
  }

  private boolean isNewUI() {
    return confGetter.getGlobalConf(GlobalConfKeys.editUniverseV2UiEnabled);
  }

  private boolean isOldGeoPartitioned(UniverseDefinitionTaskParams universe) {
    Cluster primaryCluster = universe.getPrimaryCluster();
    return CollectionUtils.isEmpty(primaryCluster.getPartitions())
        && PlacementInfoUtil.getDefaultRegion(primaryCluster) != null;
  }

  // Rejects converting the primary to a single partition (a plain universe) unless allowed by
  // runtime config.
  // Converting to new geo-partitioned is allowed.
  private void checkOldGeoPartitionedConversionAllowed(
      Universe universe, UniverseDefinitionTaskParams v1Params) {
    Cluster primary = v1Params.getPrimaryCluster();
    if (primary == null || primary.getPartitions() == null || primary.getPartitions().size() != 1) {
      return;
    }
    if (!confGetter.getConfForScope(universe, UniverseConfKeys.allowOldGeoPartitionedConversion)) {
      throw new PlatformServiceException(
          CONFLICT,
          "Universe is geo-partitioned using a default region and cannot be converted to"
              + " plain universe. To allow the conversion, enable the runtime config "
              + UniverseConfKeys.allowOldGeoPartitionedConversion.getKey()
              + " and retry this operation.");
    }
  }

  // A read replica of a partitioned primary gets a default partition if it has none, and the read
  // replicas are configured on the partitions path if they or the primary have partitions.
  private void prepareReadReplicas(
      UniverseConfigureTaskParams v1Params, boolean primaryUsesPartitions) {
    if (primaryUsesPartitions) {
      v1Params.getReadOnlyClusters().forEach(this::initReadReplicaPartitions);
    }
    v1Params.newUI = usePartitionsPath(ClusterType.ASYNC, v1Params);
    if (v1Params.newUI) {
      dropDefaultRegion(v1Params, ClusterType.ASYNC);
    }
  }

  // The partitions path drops the default region. configure() rejects a default region with
  // partitions before it rebuilds the cluster placement from the partitions, so clear it first.
  private static void dropDefaultRegion(UniverseDefinitionTaskParams params, ClusterType type) {
    for (Cluster cluster : params.clusters) {
      if (cluster.clusterType != type) {
        continue;
      }
      PlacementInfoUtil.clearDefaultRegion(cluster.placementInfo);
      if (cluster.getPartitions() != null) {
        cluster
            .getPartitions()
            .forEach(p -> PlacementInfoUtil.clearDefaultRegion(p.getPlacement()));
      }
    }
  }

  private void initReadReplicaPartitions(Cluster readReplica) {
    if (readReplica.getOverallPlacement() == null) {
      throw new PlatformServiceException(BAD_REQUEST, "Placement should be provided");
    }
    initPartitions(readReplica);
  }

  private void initPartitions(Cluster cluster) {
    if (CollectionUtils.isEmpty(cluster.getPartitions())) {
      // Setting default partition.
      UniverseDefinitionTaskParams.PartitionInfo partitionInfo =
          new UniverseDefinitionTaskParams.PartitionInfo();
      partitionInfo.setDefaultPartition(true);
      // A copy, so the partition does not share the cluster placement. Partitions never carry a
      // default region.
      PlacementInfo placement = cluster.getOverallPlacement();
      if (placement != null) {
        placement = Json.fromJson(Json.toJson(placement), PlacementInfo.class);
        PlacementInfoUtil.clearDefaultRegion(placement);
      }
      partitionInfo.setPlacement(placement);
      partitionInfo.setUuid(UUID.randomUUID());
      partitionInfo.setReplicationFactor(cluster.userIntent.replicationFactor);
      partitionInfo.setName("Default");
      cluster.setPartitions(Collections.singletonList(partitionInfo));
    }
  }

  // A read replica follows a partitioned primary even without partitions of its own. An old
  // geo-partitioned primary has no partitions, so it never moves its read replica to this path.
  private boolean usePartitionsPath(
      ClusterType clusterType, UniverseDefinitionTaskParams... paramsList) {
    return hasPartitions(clusterType, paramsList)
        || (clusterType == ClusterType.ASYNC && hasPartitions(ClusterType.PRIMARY, paramsList));
  }

  private void markProviderSpecsClustersWithoutConversion(UniverseDefinitionTaskParams details) {
    Util.markProviderSpecsClustersWithoutConversionForV2(confGetter, details);
  }

  private boolean hasPartitions(
      ClusterType clusterType, UniverseDefinitionTaskParams... paramsList) {
    for (UniverseDefinitionTaskParams params : paramsList) {
      for (Cluster cluster : params.clusters) {
        if (cluster.clusterType == clusterType
            && !CollectionUtils.isEmpty(cluster.getPartitions())) {
          return true;
        }
      }
    }
    return false;
  }

  private void verifyPartitionsEdit(
      UniverseEditSpec universeEditSpec, UniverseSpec v2Universe, Universe dbUniverse) {
    for (@Valid ClusterEditSpec clusterEditSpec : universeEditSpec.getClusters()) {
      ClusterSpec clusterSpec =
          v2Universe.getClusters().stream()
              .filter(c -> c.getUuid().equals(clusterEditSpec.getUuid()))
              .findFirst()
              .orElseThrow(
                  () ->
                      new PlatformServiceException(
                          BAD_REQUEST, "Unknown clusterEditSpec " + clusterEditSpec.getUuid()));
      // When user is trying to edit placement for a universe with partitions.
      // That's probably old API client.
      // Updating partition accordingly (there should be only single one).
      if (CollectionUtils.isEmpty(clusterEditSpec.getPartitionsSpec())
          && clusterEditSpec.getPlacementSpec() != null
          && !CollectionUtils.isEmpty(clusterSpec.getPartitionsSpec())) {
        Cluster v1Cluster = ClusterMapper.INSTANCE.toV1Cluster(clusterSpec);
        UniverseDefinitionTaskParams v1DefnParams =
            UniverseDefinitionTaskParamsMapper.INSTANCE
                .toV1UniverseDefinitionTaskParamsFromEditSpec(
                    universeEditSpec, dbUniverse.getUniverseDetails());
        Cluster v1NewCluster = v1DefnParams.getClusterByUuid(v1Cluster.uuid);
        if (v1NewCluster != null) {
          if (!PlacementInfoUtil.isSamePlacement(
                  v1Cluster.placementInfo, v1NewCluster.placementInfo)
              || v1NewCluster.userIntent.replicationFactor
                  != v1Cluster.userIntent.replicationFactor) {
            if (v1Cluster.isGeoPartitioned()) {
              throw new PlatformServiceException(
                  BAD_REQUEST,
                  "Cluster is geo partitioned, please modify partitions instead of the whole"
                      + " placement");
            }
            clusterEditSpec.setPartitionsSpec(clusterSpec.getPartitionsSpec());
            log.info(
                "Detected attempt to update placement info for cluster {} with new schema!"
                    + " Updating partition spec {}",
                clusterEditSpec,
                clusterSpec.getPartitionsSpec());
            clusterEditSpec
                .getPartitionsSpec()
                .get(0)
                .placement(clusterEditSpec.getPlacementSpec())
                .replicationFactor(v1NewCluster.userIntent.replicationFactor);
          }
        }
      }
    }
  }

  public CheckResizeOptionsResp checkResizeOptions(
      UUID cUUID, UUID uniUUID, CheckResizeOptionsSpec spec) {
    Customer customer = Customer.getOrNotFound(cUUID);
    UniverseDefinitionTaskParams taskParams =
        Universe.getOrBadRequest(uniUUID, customer).getUniverseDetails();

    Cluster cluster = taskParams.getClusterByUuid(spec.getClusterUuid());
    if (cluster == null) {
      throw new PlatformServiceException(
          BAD_REQUEST,
          String.format("Cluster with UUID '%s' does not exist.", spec.getClusterUuid()));
    }
    markProviderSpecsClustersWithoutConversion(taskParams);
    if (spec.getNodeSpec() != null) {
      UserIntentMapper.checkNoSingleProviderField(
          cluster.userIntent, "node_spec", "provider_nodes_specs");
    }
    if (CollectionUtils.isNotEmpty(spec.getProviderNodesSpecs())) {
      UserIntentMapper.checkOnProviderSpecs(cluster.userIntent, "provider_nodes_specs");
      UserIntentMapper.INSTANCE.applyPerProviderResizeNodesSpecsToUserIntent(
          spec.getProviderNodesSpecs(), cluster.userIntent);
    } else if (spec.getNodeSpec() != null) {
      UserIntentMapper.applyToSingleProviderFields(
          cluster.userIntent,
          () ->
              UserIntentMapper.INSTANCE.fillUserIntentFromClusterNodeSpec(
                  spec.getNodeSpec(), cluster.userIntent));
    }
    Universe dbUniverse = Universe.getOrBadRequest(uniUUID, customer);

    PlacementInfoUtil.updateUniverseDefinitionV2(
        dbUniverse,
        taskParams,
        cluster.uuid,
        UniverseConfigureTaskParams.ClusterOperationType.EDIT);
    UniverseCRUDHandler.UpdateOptionsState updateOptionsState =
        UniverseCRUDHandler.getUpdateOptions(
            taskParams, UniverseConfigureTaskParams.ClusterOperationType.EDIT, cluster, dbUniverse);
    log.info(
        "Check resize options for universe {} cluster {}: {}",
        uniUUID,
        spec.getClusterUuid(),
        updateOptionsState);
    Set<UniverseDefinitionTaskParams.UpdateOptions> updateOptions =
        updateOptionsState.getUpdateOptions();
    List<ResizeUpdateOption> res = new ArrayList<>();
    for (UniverseDefinitionTaskParams.UpdateOptions updateOption : updateOptions) {
      try {
        res.add(ResizeUpdateOption.valueOf(updateOption.name()));
      } catch (Exception ignored) {
        log.error("Incorrect option: " + updateOption);
      }
    }
    // Kubernetes hardware/instance edits are reported by getUpdateOptions as UPDATE (rather than
    // one of the ResizeUpdateOption values) because k8s resizes are applied by recreating the
    // StatefulSet pods rather than doing a smart resize. There is no UPDATE member in
    // ResizeUpdateOption, so without this the endpoint would report no available options for k8s.
    // Surface it as FULL_MOVE, which is the only strategy supported for k8s resizes.
    if (Util.isKubernetesBasedUniverse(dbUniverse)
        && !res.contains(ResizeUpdateOption.FULL_MOVE)
        && updateOptions.contains(UniverseDefinitionTaskParams.UpdateOptions.UPDATE)) {
      res.add(ResizeUpdateOption.FULL_MOVE);
    }
    return new CheckResizeOptionsResp()
        .options(res)
        .hasResizeChanges(updateOptionsState.isHasResizeChanges())
        .resizeRestrictions(updateOptionsState.getResizeRestrictions().stream().sorted().toList());
  }

  // Before we completely replace instance type with resourceSpec for k8s,
  // initializing missing tserver/master resource specs from instanceType.
  // Explicitly requested resource specs are kept as is.
  private void fillAndVerifyK8sResourceSpecs(Cluster cluster) {
    if (Util.isKubernetesBased(cluster)
        && confGetter.getGlobalConf(GlobalConfKeys.usek8sCustomResources)) {
      KubernetesUtil.fillMissingK8sNodeResourceSpecsFromInstanceType(
          cluster.clusterType, cluster.userIntent, confGetter);
      UUID providerUUID = Util.getSingleProviderUUID(cluster);
      if (cluster.userIntent.getTserverK8SNodeResourceSpec(providerUUID) == null) {
        throw new PlatformServiceException(
            BAD_REQUEST, "instance_type or k8s_tserver_resource_spec is required");
      }
      if (cluster.clusterType == ClusterType.PRIMARY
          && cluster.userIntent.getMasterK8SNodeResourceSpec(providerUUID) == null) {
        throw new PlatformServiceException(
            BAD_REQUEST, "instance_type or k8s_master_resource_spec is required");
      }
    }
  }
}
