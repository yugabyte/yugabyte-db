// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.commissioner.tasks;

import static com.yugabyte.yw.commissioner.UpgradeTaskBase.SPLIT_FALLBACK;
import static com.yugabyte.yw.commissioner.UpgradeTaskBase.isBatchRollEnabled;
import static com.yugabyte.yw.commissioner.UserTaskDetails.SubTaskGroupType.RotatingCert;
import static play.mvc.Http.Status.BAD_REQUEST;

import com.fasterxml.jackson.databind.JsonNode;
import com.google.common.collect.ImmutableList;
import com.google.common.collect.ImmutableMap;
import com.google.common.collect.ImmutableSet;
import com.google.common.collect.Iterables;
import com.google.common.collect.Sets;
import com.yugabyte.yw.cloud.CloudAPI;
import com.yugabyte.yw.commissioner.BaseTaskDependencies;
import com.yugabyte.yw.commissioner.Common;
import com.yugabyte.yw.commissioner.Common.CloudType;
import com.yugabyte.yw.commissioner.HookInserter;
import com.yugabyte.yw.commissioner.ITask;
import com.yugabyte.yw.commissioner.TaskExecutor;
import com.yugabyte.yw.commissioner.TaskExecutor.SubTaskGroup;
import com.yugabyte.yw.commissioner.UpgradeTaskBase;
import com.yugabyte.yw.commissioner.UserTaskDetails;
import com.yugabyte.yw.commissioner.UserTaskDetails.SubTaskGroupType;
import com.yugabyte.yw.commissioner.tasks.params.NodeTaskParams;
import com.yugabyte.yw.commissioner.tasks.params.ServerSubTaskParams;
import com.yugabyte.yw.commissioner.tasks.subtasks.AnsibleClusterServerCtl;
import com.yugabyte.yw.commissioner.tasks.subtasks.AnsibleConfigureServers;
import com.yugabyte.yw.commissioner.tasks.subtasks.AnsibleCreateServer;
import com.yugabyte.yw.commissioner.tasks.subtasks.AnsibleSetupServer;
import com.yugabyte.yw.commissioner.tasks.subtasks.AnsibleUpdateNodeInfo;
import com.yugabyte.yw.commissioner.tasks.subtasks.CheckClusterConsistency;
import com.yugabyte.yw.commissioner.tasks.subtasks.CheckDuplicateInstance;
import com.yugabyte.yw.commissioner.tasks.subtasks.CheckLeaderlessTablets;
import com.yugabyte.yw.commissioner.tasks.subtasks.CheckNodesAreSafeToTakeDown;
import com.yugabyte.yw.commissioner.tasks.subtasks.CheckTabletsMovementAvailable;
import com.yugabyte.yw.commissioner.tasks.subtasks.CheckTabletsMovementAvailableForNode;
import com.yugabyte.yw.commissioner.tasks.subtasks.CheckUnderReplicatedTablets;
import com.yugabyte.yw.commissioner.tasks.subtasks.ConfigureNodeExporterTls;
import com.yugabyte.yw.commissioner.tasks.subtasks.ConfigureOOMServiceOnNode;
import com.yugabyte.yw.commissioner.tasks.subtasks.CreateTableSpaces;
import com.yugabyte.yw.commissioner.tasks.subtasks.DeleteCapacityReservation;
import com.yugabyte.yw.commissioner.tasks.subtasks.DeleteClusterFromUniverse;
import com.yugabyte.yw.commissioner.tasks.subtasks.DeleteManagedLoadBalancer;
import com.yugabyte.yw.commissioner.tasks.subtasks.DisablePitrConfig;
import com.yugabyte.yw.commissioner.tasks.subtasks.DoCapacityReservation;
import com.yugabyte.yw.commissioner.tasks.subtasks.DropTablespacesTask;
import com.yugabyte.yw.commissioner.tasks.subtasks.EnablePitrConfig;
import com.yugabyte.yw.commissioner.tasks.subtasks.EnsureManagedLoadBalancer;
import com.yugabyte.yw.commissioner.tasks.subtasks.InstanceActions;
import com.yugabyte.yw.commissioner.tasks.subtasks.InstanceExistCheck;
import com.yugabyte.yw.commissioner.tasks.subtasks.ManageCatalogUpgradeSuperUser.Action;
import com.yugabyte.yw.commissioner.tasks.subtasks.ManageCloudFederation;
import com.yugabyte.yw.commissioner.tasks.subtasks.ManageOtelCollector;
import com.yugabyte.yw.commissioner.tasks.subtasks.MoveTablesTask;
import com.yugabyte.yw.commissioner.tasks.subtasks.PersistEnableMultiTenancy;
import com.yugabyte.yw.commissioner.tasks.subtasks.PersistUseClockbound;
import com.yugabyte.yw.commissioner.tasks.subtasks.PreflightNodeCheck;
import com.yugabyte.yw.commissioner.tasks.subtasks.SaveSoftwareUpgradeProgress;
import com.yugabyte.yw.commissioner.tasks.subtasks.SetupYNP;
import com.yugabyte.yw.commissioner.tasks.subtasks.UniverseSetTlsParams;
import com.yugabyte.yw.commissioner.tasks.subtasks.UniverseUpdateRootCert;
import com.yugabyte.yw.commissioner.tasks.subtasks.UniverseUpdateRootCert.UpdateRootCertAction;
import com.yugabyte.yw.commissioner.tasks.subtasks.UpdateAndPersistAuditLoggingConfig;
import com.yugabyte.yw.commissioner.tasks.subtasks.UpdateAndPersistExportTelemetryConfig;
import com.yugabyte.yw.commissioner.tasks.subtasks.UpdateAndPersistQueryLoggingConfig;
import com.yugabyte.yw.commissioner.tasks.subtasks.UpdateClusterAPIDetails;
import com.yugabyte.yw.commissioner.tasks.subtasks.UpdateUniverseCommunicationPorts;
import com.yugabyte.yw.commissioner.tasks.subtasks.UpdateUniverseIntent;
import com.yugabyte.yw.commissioner.tasks.subtasks.ValidateNodeDiskSize;
import com.yugabyte.yw.commissioner.tasks.subtasks.WaitForClockSync;
import com.yugabyte.yw.commissioner.tasks.subtasks.WaitForMasterLeader;
import com.yugabyte.yw.commissioner.tasks.subtasks.WaitForServerReady;
import com.yugabyte.yw.commissioner.tasks.subtasks.WaitStartingFromTime;
import com.yugabyte.yw.commissioner.tasks.subtasks.YNPProvisioning;
import com.yugabyte.yw.commissioner.tasks.subtasks.check.CheckCertificateConfig;
import com.yugabyte.yw.commissioner.tasks.subtasks.check.CheckDbNodePortConnectivity;
import com.yugabyte.yw.common.DnsManager;
import com.yugabyte.yw.common.KubernetesOverridesRedactor;
import com.yugabyte.yw.common.KubernetesUtil;
import com.yugabyte.yw.common.NodeAgentClient;
import com.yugabyte.yw.common.NodeManager;
import com.yugabyte.yw.common.PlacementInfoUtil;
import com.yugabyte.yw.common.PlacementInfoUtil.SelectMastersResult;
import com.yugabyte.yw.common.PlatformServiceException;
import com.yugabyte.yw.common.RedactingService;
import com.yugabyte.yw.common.ShellProcessContext;
import com.yugabyte.yw.common.ShellResponse;
import com.yugabyte.yw.common.TableSpaceStructures;
import com.yugabyte.yw.common.TableSpaceUtil;
import com.yugabyte.yw.common.Util;
import com.yugabyte.yw.common.aeon.AeonMetricsExport;
import com.yugabyte.yw.common.audit.otel.OtelCollectorUtil;
import com.yugabyte.yw.common.certmgmt.CertConfigType;
import com.yugabyte.yw.common.certmgmt.EncryptionInTransitUtil;
import com.yugabyte.yw.common.config.CustomerConfKeys;
import com.yugabyte.yw.common.config.GlobalConfKeys;
import com.yugabyte.yw.common.config.RuntimeConfGetter;
import com.yugabyte.yw.common.config.UniverseConfKeys;
import com.yugabyte.yw.common.export.TelemetryConfig;
import com.yugabyte.yw.common.gflags.AutoFlagUtil;
import com.yugabyte.yw.common.gflags.GFlagsUtil;
import com.yugabyte.yw.common.gflags.SpecificGFlags;
import com.yugabyte.yw.common.helm.HelmUtils;
import com.yugabyte.yw.common.kms.util.EncryptionAtRestUtil;
import com.yugabyte.yw.common.utils.CapacityReservationUtil;
import com.yugabyte.yw.common.utils.ManagedLoadBalancerUtil;
import com.yugabyte.yw.forms.AZUpgradeState;
import com.yugabyte.yw.forms.AdditionalServicesStateData;
import com.yugabyte.yw.forms.CanaryPauseState;
import com.yugabyte.yw.forms.CertsRotateParams;
import com.yugabyte.yw.forms.ConfigureDBApiParams;
import com.yugabyte.yw.forms.RollMaxBatchSize;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams.Cluster;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams.ClusterType;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams.ExposingServiceState;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams.UserIntent;
import com.yugabyte.yw.forms.UniverseTaskParams;
import com.yugabyte.yw.forms.UniverseTaskParams.CommunicationPorts;
import com.yugabyte.yw.forms.UpgradeTaskParams;
import com.yugabyte.yw.forms.UpgradeTaskParams.UpgradeTaskSubType;
import com.yugabyte.yw.forms.UpgradeTaskParams.UpgradeTaskType;
import com.yugabyte.yw.forms.VMImageUpgradeParams.VmUpgradeTaskType;
import com.yugabyte.yw.models.AvailabilityZone;
import com.yugabyte.yw.models.CertificateInfo;
import com.yugabyte.yw.models.Customer;
import com.yugabyte.yw.models.HookScope.TriggerType;
import com.yugabyte.yw.models.NodeInstance;
import com.yugabyte.yw.models.Provider;
import com.yugabyte.yw.models.Region;
import com.yugabyte.yw.models.TaskInfo;
import com.yugabyte.yw.models.Universe;
import com.yugabyte.yw.models.Universe.UniverseUpdater;
import com.yugabyte.yw.models.configs.CustomerConfig;
import com.yugabyte.yw.models.helpers.CloudInfoInterface;
import com.yugabyte.yw.models.helpers.CloudSpecificInfo;
import com.yugabyte.yw.models.helpers.CrossCloudFederationDirections;
import com.yugabyte.yw.models.helpers.CrossCloudFederationTarget;
import com.yugabyte.yw.models.helpers.DeviceInfo;
import com.yugabyte.yw.models.helpers.ManagedLoadBalancer;
import com.yugabyte.yw.models.helpers.ManagedLoadBalancerState;
import com.yugabyte.yw.models.helpers.MetricSourceState;
import com.yugabyte.yw.models.helpers.NodeDetails;
import com.yugabyte.yw.models.helpers.NodeDetails.MasterState;
import com.yugabyte.yw.models.helpers.NodeDetails.NodeState;
import com.yugabyte.yw.models.helpers.NodeStatus;
import com.yugabyte.yw.models.helpers.PlacementInfo;
import com.yugabyte.yw.models.helpers.UpgradeDetails.YsqlMajorVersionUpgradeState;
import java.io.File;
import java.io.IOException;
import java.time.Duration;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.Collection;
import java.util.Collections;
import java.util.Comparator;
import java.util.EnumSet;
import java.util.HashMap;
import java.util.HashSet;
import java.util.LinkedHashMap;
import java.util.LinkedHashSet;
import java.util.List;
import java.util.Map;
import java.util.Objects;
import java.util.Optional;
import java.util.Set;
import java.util.TreeSet;
import java.util.UUID;
import java.util.concurrent.atomic.AtomicBoolean;
import java.util.function.BiConsumer;
import java.util.function.BiFunction;
import java.util.function.Consumer;
import java.util.function.Function;
import java.util.function.Predicate;
import java.util.function.Supplier;
import java.util.regex.Matcher;
import java.util.regex.Pattern;
import java.util.stream.Collectors;
import java.util.stream.Stream;
import javax.annotation.Nullable;
import javax.inject.Inject;
import lombok.extern.slf4j.Slf4j;
import org.apache.commons.collections4.CollectionUtils;
import org.apache.commons.lang3.StringUtils;
import org.apache.commons.lang3.tuple.Pair;
import play.libs.Json;

/**
 * Abstract base class for all tasks that create/edit the universe definition. These include the
 * create universe task and all forms of edit universe tasks. Note that the delete universe task
 * extends the UniverseTaskBase, as it does not depend on the universe definition.
 */
@Slf4j
public abstract class UniverseDefinitionTaskBase extends UniverseTaskBase {

  // Collector config rewrites queued by queueOtelCollectorConfigRewrite, by node name.
  private final Map<String, NodeDetails> otelRewriteNodes = new LinkedHashMap<>();
  private final Map<String, Boolean> otelRewriteIgnoreErrors = new HashMap<>();

  @Inject
  protected UniverseDefinitionTaskBase(BaseTaskDependencies baseTaskDependencies) {
    super(baseTaskDependencies);
  }

  // Enum for specifying the universe operation type.
  public enum UniverseOpType {
    CREATE,
    EDIT
  }

  public enum PortType {
    HTTP,
    RPC
  }

  // Constants needed for parsing a templated node name tag (for AWS).
  public static final String NODE_NAME_KEY = "Name";
  public static final String TABLET_SERVERS_URL_FORMAT = "http://%s:%d/api/v1/tablet-servers";

  private static class TemplatedTags {

    private static final String DOLLAR = "$";
    private static final String LBRACE = "{";
    private static final String PREFIX = DOLLAR + LBRACE;
    private static final int PREFIX_LEN = PREFIX.length();
    private static final String SUFFIX = "}";
    private static final int SUFFIX_LEN = SUFFIX.length();
    private static final String UNIVERSE = PREFIX + "universe" + SUFFIX;
    private static final String INSTANCE_ID = PREFIX + "instance-id" + SUFFIX;
    private static final String ZONE = PREFIX + "zone" + SUFFIX;
    private static final String REGION = PREFIX + "region" + SUFFIX;
    private static final Set<String> RESERVED_TAGS =
        ImmutableSet.of(
            UNIVERSE.substring(PREFIX_LEN, UNIVERSE.length() - SUFFIX_LEN),
            ZONE.substring(PREFIX_LEN, ZONE.length() - SUFFIX_LEN),
            REGION.substring(PREFIX_LEN, REGION.length() - SUFFIX_LEN),
            INSTANCE_ID.substring(PREFIX_LEN, INSTANCE_ID.length() - SUFFIX_LEN));
  }

  // The task params.
  @Override
  protected UniverseDefinitionTaskParams taskParams() {
    return (UniverseDefinitionTaskParams) taskParams;
  }

  /**
   * This sets nodes details and some properties (that cannot be updated during edit) from the task
   * params to the universe in memory. Note that the changes are not saved to the DB in this method.
   *
   * @param universe
   * @param taskParams
   * @param isNonPrimaryCreate
   */
  public static void updateUniverseNodesAndSettings(
      Universe universe, UniverseDefinitionTaskParams taskParams, boolean isNonPrimaryCreate) {
    // Persist the updated information about the universe.
    // It should have been marked as being edited in lockUniverseForUpdate().
    UniverseDefinitionTaskParams universeDetails = universe.getUniverseDetails();
    if (!universeDetails.updateInProgress) {
      String msg =
          "Universe " + taskParams.getUniverseUUID() + " has not been marked as being updated.";
      log.error(msg);
      throw new RuntimeException(msg);
    }
    if (!isNonPrimaryCreate) {
      universeDetails.nodeDetailsSet = taskParams.nodeDetailsSet;
      universeDetails.nodePrefix = taskParams.nodePrefix;
      universeDetails.useNewHelmNamingStyle = taskParams.useNewHelmNamingStyle;
      universeDetails.setUniverseUUID(taskParams.getUniverseUUID());
      universeDetails.allowInsecure = taskParams.allowInsecure;
      universeDetails.rootAndClientRootCASame = taskParams.rootAndClientRootCASame;
      Cluster cluster = taskParams.getPrimaryCluster();
      if (cluster != null) {
        universeDetails.rootCA = null;
        universeDetails.setClientRootCA(null);
        if (EncryptionInTransitUtil.isRootCARequired(taskParams)) {
          universeDetails.rootCA = taskParams.rootCA;
        } else if (taskParams.rootCA != null && taskParams.getClientRootCA() != null) {
          // For backward compatibility: when rootAndClientRootCASame is true and rootCA
          // is set to clientRootCA (even though node-to-node encryption is disabled),
          // we need to preserve it as some parts of the codebase (e.g., kubernetes)
          // use rootCA for Client to Node Encryption.
          universeDetails.rootCA = taskParams.rootCA;
        }
        if (EncryptionInTransitUtil.isClientRootCARequired(taskParams)) {
          universeDetails.setClientRootCA(taskParams.getClientRootCA());
        }
        universeDetails.xClusterInfo = taskParams.xClusterInfo;
      } // else non-primary (read-only / add-on) cluster edit mode.
    } else {
      // Combine the existing nodes with new non-primary (read-only / add-on) cluster nodes.
      universeDetails.nodeDetailsSet.addAll(taskParams.nodeDetailsSet);
    }
    if (taskParams.universeSettings != null) {
      universeDetails.universeSettings = taskParams.universeSettings;
    }
    universe.setUniverseDetails(universeDetails);
  }

  /**
   * Writes all the user intent to the universe.
   *
   * @return
   */
  public Universe writeUserIntentToUniverse() {
    return writeUserIntentToUniverse(false);
  }

  /**
   * Writes the user intent to the universe. In case of readonly cluster creation we only append
   * taskParams().nodeDetailsSet to existing universe details.
   *
   * @param isReadOnlyCreate only readonly cluster being created info needs persistence.
   */
  public Universe writeUserIntentToUniverse(boolean isReadOnlyCreate) {
    // Create the update lambda.
    UniverseUpdater updater =
        universe -> {
          updateUniverseNodesAndSettings(universe, taskParams(), isReadOnlyCreate);
          if (!isReadOnlyCreate) {
            universe
                .getUniverseDetails()
                .upsertPrimaryCluster(
                    taskParams().getPrimaryCluster().userIntent,
                    taskParams().getPrimaryCluster().getPartitions(),
                    taskParams().getPrimaryCluster().placementInfo);
          } else {
            for (Cluster readOnlyCluster : taskParams().getReadOnlyClusters()) {
              universe
                  .getUniverseDetails()
                  .upsertCluster(
                      readOnlyCluster.userIntent,
                      readOnlyCluster.getPartitions(),
                      readOnlyCluster.placementInfo,
                      readOnlyCluster.uuid);
            }
          }
        };
    // Perform the update. If unsuccessful, this will throw a runtime exception which we do not
    // catch as we want to fail.
    Universe universe = saveUniverseDetails(updater);
    log.trace("Wrote user intent for universe {}.", taskParams().getUniverseUUID());

    // Return the universe object that we have already updated.
    return universe;
  }

  /**
   * Delete a cluster from the universe.
   *
   * @param clusterUUID uuid of the cluster user wants to delete.
   */
  public void deleteClusterFromUniverse(UUID clusterUUID) {
    UniverseUpdater updater =
        new UniverseUpdater() {
          @Override
          public void run(Universe universe) {
            UniverseDefinitionTaskParams universeDetails = universe.getUniverseDetails();
            universeDetails.deleteCluster(clusterUUID);
            universe.setUniverseDetails(universeDetails);
          }
        };
    saveUniverseDetails(updater);
    log.info("Universe {} : Delete cluster {} done.", taskParams().getUniverseUUID(), clusterUUID);
  }

  // Check allowed patterns for tagValue.
  public static void checkTagPattern(String tagValue) {
    if (tagValue == null || tagValue.isEmpty()) {
      throw new IllegalArgumentException("Invalid value '" + tagValue + "' for " + NODE_NAME_KEY);
    }

    int numPrefix = StringUtils.countMatches(tagValue, TemplatedTags.PREFIX);
    int numSuffix = StringUtils.countMatches(tagValue, TemplatedTags.SUFFIX);
    if (numPrefix != numSuffix) {
      throw new IllegalArgumentException(
          "Number of '"
              + TemplatedTags.PREFIX
              + "' does not "
              + "match '"
              + TemplatedTags.SUFFIX
              + "' count in "
              + tagValue);
    }

    // Find all the content repeated within all the "{" and "}". These will be matched againt
    // supported keywords for tags.
    Pattern pattern =
        Pattern.compile(
            "\\"
                + TemplatedTags.DOLLAR
                + "\\"
                + TemplatedTags.LBRACE
                + "(.*?)\\"
                + TemplatedTags.SUFFIX);
    Matcher matcher = pattern.matcher(tagValue);
    Set<String> keys = new HashSet<String>();
    while (matcher.find()) {
      String match = matcher.group(1);
      if (keys.contains(match)) {
        throw new IllegalArgumentException("Duplicate " + match + " in " + NODE_NAME_KEY + " tag.");
      }
      if (!TemplatedTags.RESERVED_TAGS.contains(match)) {
        throw new IllegalArgumentException(
            "Invalid variable "
                + match
                + " in "
                + NODE_NAME_KEY
                + " tag. Should be one of "
                + TemplatedTags.RESERVED_TAGS);
      }
      keys.add(match);
    }
    log.trace("Found tags keys : {}", keys);

    if (!tagValue.contains(TemplatedTags.INSTANCE_ID)) {
      throw new IllegalArgumentException(
          "'"
              + TemplatedTags.INSTANCE_ID
              + "' should be part of "
              + NODE_NAME_KEY
              + " value "
              + tagValue);
    }
  }

  private static String getTagBasedName(
      String tagValue, Cluster cluster, int nodeIdx, String region, String az) {
    return tagValue
        .replace(TemplatedTags.UNIVERSE, cluster.userIntent.universeName)
        .replace(TemplatedTags.INSTANCE_ID, Integer.toString(nodeIdx))
        .replace(TemplatedTags.ZONE, az)
        .replace(TemplatedTags.REGION, region);
  }

  /**
   * Method to derive the expected node name from the input parameters.
   *
   * @param cluster The cluster containing the node.
   * @param tagValue Templated name tag to use to derive the final node name.
   * @param prefix Name prefix if not templated.
   * @param nodeIdx index to be used in node name.
   * @param region region in which this node is present.
   * @param az zone in which this node is present.
   * @return a string which can be used as the node name.
   */
  public static String getNodeName(
      Cluster cluster, String tagValue, String prefix, int nodeIdx, String region, String az) {
    if (!tagValue.isEmpty()) {
      checkTagPattern(tagValue);
    }

    String newName = "";
    if (cluster.clusterType == ClusterType.ASYNC || cluster.clusterType == ClusterType.ADDON) {
      String discriminator;
      switch (cluster.clusterType) {
        case ASYNC:
          discriminator = Universe.READONLY;
          break;
        case ADDON:
          discriminator = Universe.ADDON;
          break;
        default:
          throw new IllegalArgumentException("Invalid cluster type " + cluster.clusterType);
      }

      if (tagValue.isEmpty()) {
        newName = prefix + discriminator + cluster.index + Universe.NODEIDX_PREFIX + nodeIdx;
      } else {
        newName =
            getTagBasedName(tagValue, cluster, nodeIdx, region, az) + discriminator + cluster.index;
      }
    } else {
      if (tagValue.isEmpty()) {
        newName = prefix + Universe.NODEIDX_PREFIX + nodeIdx;
      } else {
        newName = getTagBasedName(tagValue, cluster, nodeIdx, region, az);
      }
    }

    log.info("Node name " + newName + " at index " + nodeIdx);

    return newName;
  }

  // Set the universes' node prefix for universe creation op. And node names/indices of all the
  // being added nodes.
  public void setNodeNames(Universe universe) {
    if (universe == null) {
      throw new IllegalArgumentException("Invalid universe to update node names.");
    }

    PlacementInfoUtil.populateClusterIndices(taskParams());

    Cluster primaryCluster = taskParams().getPrimaryCluster();
    if (primaryCluster == null) {
      // Can be here for ReadReplica cluster dynamic create or edit.
      primaryCluster = universe.getUniverseDetails().getPrimaryCluster();

      if (primaryCluster == null) {
        throw new IllegalStateException(
            String.format(
                "Primary cluster not found in task for universe %s", universe.getUniverseUUID()));
      }
    }

    String nameTagValue = "";
    // Only allowing setting name through tags only for single-provider cluster.
    UUID providerUUID =
        primaryCluster.userIntent.getAllProviderUUIDs().size() == 1
            ? primaryCluster.userIntent.getAllProviderUUIDs().iterator().next()
            : null;
    if (providerUUID != null) {
      Map<String, String> useTags =
          primaryCluster.userIntent.getInstanceTagsForProvider(providerUUID);
      if (useTags.containsKey(NODE_NAME_KEY)) {
        nameTagValue = useTags.get(NODE_NAME_KEY);
      }
    }

    for (Cluster cluster : taskParams().clusters) {
      Set<NodeDetails> nodesInCluster = taskParams().getNodesInCluster(cluster.uuid);
      int startIndex =
          PlacementInfoUtil.getStartIndex(
              universe.getUniverseDetails().getNodesInCluster(cluster.uuid));
      int iter = 0;
      boolean isYSQL = universe.getUniverseDetails().getPrimaryCluster().userIntent.enableYSQL;
      boolean isYCQL = universe.getUniverseDetails().getPrimaryCluster().userIntent.enableYCQL;
      boolean isYEDIS = universe.getUniverseDetails().getPrimaryCluster().userIntent.enableYEDIS;
      for (NodeDetails node : nodesInCluster) {
        if (node.state == NodeDetails.NodeState.ToBeAdded) {
          if (node.nodeName != null) {
            throw new IllegalStateException("Node name " + node.nodeName + " cannot be preset.");
          }
          node.nodeIdx = startIndex + iter;
          node.nodeName =
              getNodeName(
                  cluster,
                  nameTagValue,
                  taskParams().nodePrefix,
                  node.nodeIdx,
                  node.cloudInfo.region,
                  node.cloudInfo.az);
          iter++;
        }
        node.isYsqlServer = isYSQL;
        node.isYqlServer = isYCQL;
        node.isRedisServer = isYEDIS;
      }
    }

    PlacementInfoUtil.ensureUniqueNodeNames(taskParams().nodeDetailsSet);
  }

  protected void setCommunicationPortsForNodes(boolean isCreate) {
    UniverseTaskParams.CommunicationPorts communicationPorts = taskParams().communicationPorts;
    if (communicationPorts == null) {
      communicationPorts = getUniverse().getUniverseDetails().communicationPorts;
    }
    for (NodeDetails nodeDetails : taskParams().nodeDetailsSet) {
      if (isCreate || nodeDetails.state == NodeState.ToBeAdded) {
        UniverseTaskParams.CommunicationPorts.setCommunicationPorts(
            communicationPorts, nodeDetails);
      }
    }
  }

  /**
   * Pick nodes from node-instance table, set the instance UUIDs to the nodes in task params and
   * reserve in memory or persist the changes to the table.
   *
   * @param commitReservedNodes persist the changes to DB if it is true, else the changes are held
   *     in memory (reserve). Nodes must be released using {@link #releaseReservedNodes()} on
   *     failure after the reservation.
   */
  public void updateOnPremNodeUuidsOnTaskParams(boolean commitReservedNodes) {
    for (Cluster cluster : taskParams().clusters) {
      Set<NodeDetails> onpremNodes = new HashSet<>();
      for (NodeDetails nodeDetails : taskParams().getNodesInCluster(cluster.uuid)) {
        if (cluster.getProviderCloudType(nodeDetails) == CloudType.onprem) {
          onpremNodes.add(nodeDetails);
        }
      }
      if (!onpremNodes.isEmpty()) {
        reserveOnPremNodes(cluster, onpremNodes, commitReservedNodes);
      }
    }
  }

  public void setCloudNodeUuids(Universe universe) {
    // Set deterministic node UUIDs for nodes in the cloud.
    taskParams().clusters.stream()
        .flatMap(c -> taskParams().getNodesInCluster(c.uuid).stream())
        .filter(
            n ->
                taskParams().getClusterByUuid(n.placementUuid).getProviderCloudType(n)
                    != CloudType.onprem)
        .filter(n -> n.state == NodeDetails.NodeState.ToBeAdded)
        .forEach(n -> n.nodeUuid = Util.generateNodeUUID(universe.getUniverseUUID(), n.nodeName));
  }

  /**
   * Reserve onprem nodes with the option to commit the changes in database or just keep in memory.
   */
  public void reserveOnPremNodes(
      Cluster cluster, Set<NodeDetails> clusterNodes, boolean commitReservedNodes) {
    if (cluster.userIntent.getAllCloudTypes().contains(CloudType.onprem)) {
      AtomicBoolean checkReserved = new AtomicBoolean(true);
      Function<NodeDetails, Provider> providerGetter = Util.getProviderGetter(cluster);
      clusterNodes.stream()
          .filter(n -> cluster.uuid.equals(n.placementUuid))
          .filter(n -> providerGetter.apply(n).getCloudCode() == CloudType.onprem)
          .filter(n -> n.state == NodeState.ToBeAdded || n.state == NodeState.Decommissioned)
          .collect(Collectors.groupingBy(n -> cluster.userIntent.getInstanceTypeForNode(n)))
          .forEach(
              (instanceType, nodes) -> {
                Map<UUID, Set<String>> onpremAzToNodes = new HashMap<>();
                nodes.stream()
                    .forEach(
                        n ->
                            onpremAzToNodes
                                .computeIfAbsent(n.azUuid, k -> new HashSet<>())
                                .add(n.nodeName));
                Map<String, NodeInstance> nodeMap =
                    NodeInstance.reserveNodes(
                        cluster.uuid, onpremAzToNodes, instanceType, checkReserved.get());
                // To avoid subsequent fails if there are different instanceTypes and commit = false
                checkReserved.set(false);
                if (commitReservedNodes) {
                  NodeInstance.commitReservedNodes(cluster.uuid);
                }
                clusterNodes.stream()
                    .forEach(
                        n -> {
                          NodeInstance instance = nodeMap.get(n.nodeName);
                          if (instance != null) {
                            n.nodeUuid = instance.getNodeUuid();
                          }
                        });
              });
    }
  }

  /** Release the reserved nodes (if any) from memory. */
  public void releaseReservedNodes() {
    for (Cluster cluster : taskParams().clusters) {
      if (cluster.userIntent.getAllCloudTypes().contains(CloudType.onprem)) {
        NodeInstance.releaseReservedNodes(cluster.uuid);
      }
    }
  }

  /** Commit the reserved nodes in memory to database. */
  public void commitReservedNodes() {
    for (Cluster cluster : taskParams().clusters) {
      if (taskParams().nodeDetailsSet != null) {
        for (NodeDetails nodeDetails : taskParams().getNodesInCluster(cluster.uuid)) {
          if (cluster.getProviderCloudType(nodeDetails) == CloudType.onprem
              && (nodeDetails.state == NodeState.ToBeAdded
                  || nodeDetails.state == NodeState.Decommissioned)) {
            NodeInstance.commitReservedNodes(cluster.uuid);
            break;
          }
        }
      }
    }
  }

  @Override
  protected boolean maybeRunOnlyPrechecks() {
    try {
      return super.maybeRunOnlyPrechecks();
    } finally {
      releaseReservedNodes();
    }
  }

  public SelectMastersResult selectAndApplyMasters() {
    return selectMasters(null, true);
  }

  public SelectMastersResult selectMasters(String masterLeader) {
    return selectMasters(masterLeader, false);
  }

  private SelectMastersResult selectMasters(String masterLeader, boolean applySelection) {
    UniverseDefinitionTaskParams.Cluster primaryCluster = taskParams().getPrimaryCluster();
    if (primaryCluster != null) {
      Set<UUID> zonesForMasters = PlacementInfoUtil.getZonesForMasters(primaryCluster);
      log.debug("Zones for masters {}", zonesForMasters);
      SelectMastersResult result =
          PlacementInfoUtil.selectMasters(
              masterLeader,
              taskParams().nodeDetailsSet,
              node -> zonesForMasters.contains(node.azUuid),
              applySelection,
              taskParams().clusters);
      Set<NodeDetails> primaryNodes = taskParams().getNodesInCluster(primaryCluster.uuid);
      log.info(
          "Active masters count after balancing = "
              + PlacementInfoUtil.getNumActiveMasters(primaryNodes));
      if (!result.addedMasters.isEmpty()) {
        log.info("Masters to be added/started: " + result.addedMasters);
        if (primaryCluster.userIntent.dedicatedNodes) {
          taskParams().nodeDetailsSet.addAll(result.addedMasters);
        }
      }
      if (!result.removedMasters.isEmpty()) {
        log.info("Masters to be removed/stopped: " + result.removedMasters);
      }
      return result;
    }
    return SelectMastersResult.NONE;
  }

  public void verifyMastersSelection(SelectMastersResult selection) {
    UniverseDefinitionTaskParams.Cluster primaryCluster = taskParams().getPrimaryCluster();
    if (primaryCluster != null) {
      log.trace("Masters verification for PRIMARY cluster");
      Set<NodeDetails> primaryNodes = taskParams().getNodesInCluster(primaryCluster.uuid);
      PlacementInfoUtil.verifyMastersSelection(
          primaryNodes, primaryCluster.userIntent.replicationFactor, selection);
    } else {
      log.trace("Masters verification skipped - no PRIMARY cluster found");
    }
  }

  /**
   * Get the number of masters to be placed in the availability zones.
   *
   * @param pi : the placement info in which the masters need to be placed.
   */
  public void selectNumMastersAZ(PlacementInfo pi) {
    selectNumMastersAZ(pi, taskParams().getPrimaryCluster());
  }

  /**
   * Same as {@link #selectNumMastersAZ(PlacementInfo)}, using the RF and master zones of the given
   * primary cluster instead of the one in the task params.
   */
  public void selectNumMastersAZ(PlacementInfo pi, Cluster cluster) {
    UserIntent userIntent = cluster.userIntent;
    int numTotalMasters = userIntent.replicationFactor;
    PlacementInfoUtil.selectNumMastersAZ(
        pi, numTotalMasters, PlacementInfoUtil.getZonesForMasters(cluster));
  }

  // Utility method so that the same tasks can be executed in StopNodeInUniverse.java
  // part of the automatic restart process of a master, if applicable, as well as in
  // StartMasterOnNode.java for any user-specified master starts.
  public void createStartMasterOnNodeTasks(
      Universe universe,
      NodeDetails currentNode,
      @Nullable NodeDetails stoppingNode,
      boolean isStoppable,
      boolean ignoreStopError) {
    createStartMasterOnNodeTasks(
        universe,
        currentNode,
        stoppingNode,
        isStoppable,
        ignoreStopError,
        false /*ignoreMasterAddrsUpdateError*/,
        false /* keepTserverRunning */);
  }

  public void createStartMasterOnNodeTasks(
      Universe universe,
      NodeDetails currentNode,
      @Nullable NodeDetails stoppingNode,
      boolean isStoppable,
      boolean ignoreStopError,
      boolean ignoreMasterAddrsUpdateError,
      boolean keepTserverRunning) {

    Set<NodeDetails> nodeSet = ImmutableSet.of(currentNode);
    if (currentNode.masterState != MasterState.Configured) {
      // Check that installed MASTER software version is consistent.
      createSoftwareInstallTasks(
          nodeSet,
          ServerType.MASTER,
          null,
          SubTaskGroupType.InstallingSoftware,
          null /* ysqlMajorVersionUpgradeState */);

      // TODO Configuration subtasks may be skipped if it is already a master.
      // Update master configuration on the node.
      createConfigureServerTasks(
              nodeSet,
              params -> {
                params.isMasterInShellMode = true;
                params.updateMasterAddrsOnly = true;
                params.isMaster = true;
                params.resetMasterState = true;
              })
          .setSubTaskGroupType(SubTaskGroupType.ConfigureUniverse);

      // Set gflags for master.
      createGFlagsOverrideTasks(
          nodeSet,
          ServerType.MASTER,
          true /* isShell */,
          VmUpgradeTaskType.None,
          false /*ignoreUseCustomImageConfig*/);
    }

    // Copy the source root certificate to the node.
    createTransferXClusterCertsCopyTasks(nodeSet, universe, SubTaskGroupType.InstallingSoftware);

    // Start a master process.
    createStartMasterProcessTasks(nodeSet);

    // Add master to the quorum.
    createChangeConfigTasks(currentNode, true /* isAdd */, SubTaskGroupType.ConfigureUniverse);

    if (stoppingNode != null && stoppingNode.isMaster) {
      // Perform master change only after the new master is added.
      createChangeConfigTasks(stoppingNode, false /* isAdd */, SubTaskGroupType.ConfigureUniverse);
      if (isStoppable) {
        createStopServerTasks(
                Collections.singleton(stoppingNode),
                ServerType.MASTER,
                params -> {
                  params.isIgnoreError = ignoreStopError;
                  params.deconfigure = true;
                })
            .setSubTaskGroupType(SubTaskGroupType.ConfigureUniverse);
        // TODO this may not be needed as change master config is already done.
        createWaitForMasterLeaderTask().setSubTaskGroupType(SubTaskGroupType.ConfigureUniverse);
      }
      // Update this so that it is not added as a master in config update.
      createUpdateNodeProcessTask(stoppingNode.nodeName, ServerType.MASTER, false)
          .setSubTaskGroupType(SubTaskGroupType.ConfigureUniverse);
    }

    // Update all server conf files because there was a master change.
    createMasterInfoUpdateTask(
        universe, currentNode, stoppingNode, ignoreMasterAddrsUpdateError, keepTserverRunning);
    // In failover, also the old node, which stays a tserver. Failover is best effort for both: the
    // old node is often unhealthy, and a collector error must not fail a failover.
    Set<NodeDetails> rewriteNodes = new HashSet<>(nodeSet);
    if (stoppingNode != null && keepTserverRunning && isStoppable) {
      rewriteNodes.add(stoppingNode);
    }
    queueOtelCollectorConfigRewrite(rewriteNodes, keepTserverRunning /* ignoreErrors */);
  }

  public void ensureRemoteProcessState(
      Universe universe, NodeDetails node, String processName, boolean ensureRunning) {
    List<String> command = Util.getCheckProcessStatusCommand("yugabyte", processName);
    log.debug(
        "Ensuring {} process running state={} for {} using command {}",
        processName,
        ensureRunning,
        node.nodeName,
        command);
    ShellResponse response = nodeUniverseManager.runCommand(node, universe, command);
    String message = response.processErrors().getMessage();
    log.debug("Output of command {} for node {}: {}", command, node.nodeName, message);
    boolean isProcessRunningOrEnabled =
        StringUtils.isNotBlank(message)
            && (message.contains(processName) || message.contains("enabled"));
    if (isProcessRunningOrEnabled != ensureRunning) {
      String errMsg =
          String.format(
              "Process %s must be %s on node %s but it is not",
              processName, ensureRunning ? "running/enabled" : "stopped/disabled", node.nodeName);
      log.error(errMsg);
      throw new IllegalStateException(errMsg);
    }
  }

  /**
   * This finds a tserver only node to start a new master to replace the master on the current node.
   * It returns the node name which can be searched in the universe in context.
   *
   * <p>Note: Do not run this in DB transaction block as this can take a while.
   *
   * @param universe the universe.
   * @param currentNode the current node to be replaced.
   * @param pickNewNode true to make sure no nodes are already marked for master for safety, false
   *     to pick only the marked node.
   * @return name of the replacement node.
   */
  public String findReplacementMaster(
      Universe universe, NodeDetails currentNode, boolean pickNewNode) {
    if ((currentNode.isMaster || currentNode.masterState == MasterState.ToStop)
        && currentNode.dedicatedTo == null) {
      List<NodeDetails> candidates =
          universe.getNodes().stream()
              .filter(n -> !n.autoSyncMasterAddrs)
              .filter(
                  n ->
                      (n.dedicatedTo == null || n.dedicatedTo != ServerType.TSERVER)
                          && Objects.equals(n.placementUuid, currentNode.placementUuid)
                          && !n.getNodeName().equals(currentNode.getNodeName())
                          && n.getRegion().equals(currentNode.getRegion())
                          && n.getZone().equals(currentNode.getZone()))
              .collect(Collectors.toList());
      if (candidates.isEmpty()) {
        log.debug(
            "No master replacement found for node {} in universe {}",
            currentNode.getNodeName(),
            universe.getUniverseUUID());
        return null;
      }
      // Find the already marked nodes.
      List<NodeDetails> markedNodes =
          candidates.stream()
              .filter(
                  n ->
                      n.masterState == MasterState.ToStart
                          || n.masterState == MasterState.Configured)
              .peek(
                  n ->
                      log.info(
                          "Found candidate master node {} in universe {}",
                          n.getNodeName(),
                          universe.getUniverseUUID()))
              .collect(Collectors.toList());
      if (markedNodes.size() > 1) {
        String errMsg =
            String.format(
                "Multiple nodes %s are marked to start master in universe %s. Only one node must be"
                    + " marked",
                markedNodes.stream()
                    .map(NodeDetails::getNodeName)
                    .collect(Collectors.joining(", ")),
                universe.getUniverseUUID());
        log.error(errMsg);
        throw new IllegalStateException(errMsg);
      }
      NodeDetails selectedNode = Iterables.getOnlyElement(markedNodes, null);
      if (selectedNode != null) {
        if (pickNewNode) {
          String errMsg =
              String.format(
                  "Node %s in universe %s is already marked to start master against picking a new"
                      + " node",
                  selectedNode.getNodeName(), universe.getUniverseUUID());
          log.error(errMsg);
          throw new IllegalStateException(errMsg);
        }
        log.info(
            "Found replacement node {} in universe {}",
            selectedNode.getNodeName(),
            universe.getUniverseUUID());
        if (selectedNode.masterState == MasterState.ToStart) {
          ensureRemoteProcessState(universe, selectedNode, "yb-master", false);
        }
        return selectedNode.getNodeName();
      }
      if (pickNewNode) {
        Collections.shuffle(candidates);
        Set<NodeDetails> liveTserverNodes = getLiveTserverNodes(universe);
        // This picks up an eligible node from the candidates.
        Optional<NodeDetails> optional =
            candidates.stream()
                .filter(n -> NodeState.Live.equals(n.state) && !n.isMaster)
                .filter(n -> liveTserverNodes.contains(n))
                .peek(
                    n ->
                        log.info(
                            "Found candidate master node {} in universe {}",
                            n.getNodeName(),
                            universe.getUniverseUUID()))
                .findFirst();
        if (optional.isPresent()) {
          selectedNode = optional.get();
          log.info(
              "Found replacement node {} in universe {}",
              selectedNode.getNodeName(),
              universe.getUniverseUUID());
          ensureRemoteProcessState(universe, selectedNode, "yb-master", false);
          return selectedNode.getNodeName();
        }
      }
      // Ignore case for pickNewNode = false and selectedNode = null.
    }
    log.info(
        "No replacement found for node {} with isMaster={} and masterState={}",
        currentNode.getNodeName(),
        currentNode.isMaster,
        currentNode.masterState);
    return null;
  }

  public void createMasterReplacementTasks(
      Universe universe,
      NodeDetails currentNode,
      Supplier<NodeDetails> replacementSupplier,
      boolean isStoppable,
      boolean ignoreStopError) {
    createMasterReplacementTasks(
        universe,
        currentNode,
        replacementSupplier,
        isStoppable,
        ignoreStopError,
        false /* ignoreMasterAddrsUpdateError */,
        false /* keepTserverRunning */);
  }

  /**
   * Creates tasks to start master process on a replacement node given by the supplier only if the
   * current node is a master. Call this method after tserver on the current node is stopped.
   *
   * @param universe the universe to which the nodes belong.
   * @param currentNode the current node being stopped.
   * @param replacementSupplier the supplier for the replacement node.
   * @param isStoppable true if the current node can stopped.
   * @param ignoreStopError true if any error on stopping the current node is to be ignored.
   * @param ignoreMasterAddrsUpdateError true if master address update needs to be ignored.
   * @param keepTserverRunning true to keep tserver running in the node where master is being
   *     stopped.
   */
  public void createMasterReplacementTasks(
      Universe universe,
      NodeDetails currentNode,
      Supplier<NodeDetails> replacementSupplier,
      boolean isStoppable,
      boolean ignoreStopError,
      boolean ignoreMasterAddrsUpdateError,
      boolean keepTserverRunning) {
    if (currentNode.masterState != MasterState.ToStop) {
      log.info(
          "Current node {} is not a master to be stopped. Ignoring master replacement",
          currentNode.getNodeName());
      return;
    }
    NodeDetails newMasterNode = replacementSupplier.get();
    if (newMasterNode == null) {
      log.info("No eligible node found to move master from node {}", currentNode.getNodeName());
      createChangeConfigTasks(
          currentNode, false /* isAdd */, SubTaskGroupType.StoppingNodeProcesses);
      // Stop the master process on this node after this current master is removed.
      if (isStoppable) {
        createStopServerTasks(
                Collections.singleton(currentNode),
                ServerType.MASTER,
                params -> {
                  params.isIgnoreError = ignoreStopError;
                  params.deconfigure = true;
                })
            .setSubTaskGroupType(SubTaskGroupType.StoppingNodeProcesses);
        // TODO this may not be needed as change master config is already done.
        createWaitForMasterLeaderTask().setSubTaskGroupType(SubTaskGroupType.StoppingNodeProcesses);
      }
      // Update this so that it is not added as a master in config update.
      createUpdateNodeProcessTask(currentNode.getNodeName(), ServerType.MASTER, false)
          .setSubTaskGroupType(SubTaskGroupType.StoppingNodeProcesses);
      // Now isTserver and isMaster are both false for this stopped node.
      createMasterInfoUpdateTask(
          universe, null, currentNode, ignoreMasterAddrsUpdateError, keepTserverRunning);
    } else if (newMasterNode.masterState == MasterState.ToStart
        || newMasterNode.masterState == MasterState.Configured) {
      log.info(
          "Automatically bringing up master for under replicated universe {} ({}) on node {}.",
          universe.getUniverseUUID(),
          universe.getName(),
          newMasterNode.getNodeName());
      // Update node state to Starting Master.
      createSetNodeStateTask(newMasterNode, NodeState.Starting)
          .setSubTaskGroupType(SubTaskGroupType.StartingMasterProcess);
      // This method takes care of master config change.
      createStartMasterOnNodeTasks(
          universe,
          newMasterNode,
          currentNode,
          isStoppable,
          ignoreStopError,
          ignoreMasterAddrsUpdateError,
          keepTserverRunning);
      createSetNodeStateTask(newMasterNode, NodeDetails.NodeState.Live)
          .setSubTaskGroupType(SubTaskGroupType.StartingMasterProcess);
    }
  }

  public void createGFlagsOverrideTasks(Collection<NodeDetails> nodes, ServerType taskType) {
    createGFlagsOverrideTasks(
        nodes,
        taskType,
        false /* isShell */,
        VmUpgradeTaskType.None,
        false /*ignoreUseCustomImageConfig*/);
  }

  public void createGFlagsOverrideTasks(
      Collection<NodeDetails> nodes,
      ServerType serverType,
      boolean isMasterInShellMode,
      VmUpgradeTaskType vmUpgradeTaskType,
      boolean ignoreUseCustomImageConfig) {
    createGFlagsOverrideTasks(
        nodes,
        serverType,
        params -> {
          params.isMasterInShellMode = isMasterInShellMode;
          params.vmUpgradeTaskType = vmUpgradeTaskType;
          params.ignoreUseCustomImageConfig = ignoreUseCustomImageConfig;
        });
  }

  public SubTaskGroup createGFlagsOverrideTasks(
      Collection<NodeDetails> nodes,
      ServerType serverType,
      Consumer<AnsibleConfigureServers.Params> paramsCustomizer) {
    SubTaskGroup subTaskGroup = createSubTaskGroup("AnsibleConfigureServersGFlags");
    Universe universe = Universe.getOrBadRequest(taskParams().getUniverseUUID());

    for (NodeDetails node : nodes) {
      Cluster cluster = taskParams().getClusterByUuid(node.placementUuid);
      UserIntent userIntent = cluster.userIntent;

      AnsibleConfigureServers.Params params =
          getBaseAnsibleServerTaskParams(
              userIntent,
              node,
              serverType,
              UpgradeTaskParams.UpgradeTaskType.GFlags,
              null /* taskSubType */);
      // Set the device information (numVolumes, volumeSize, etc.)
      params.deviceInfo = userIntent.evaluateDeviceInfoForNode(node);
      // Add the node name.
      params.nodeName = node.nodeName;
      // Add the universe uuid.
      params.setUniverseUUID(taskParams().getUniverseUUID());
      // Add the az uuid.
      params.azUuid = node.azUuid;
      params.placementUuid = node.placementUuid;
      // Sets the isMaster field
      params.isMaster = node.isMaster;
      params.enableYSQL = userIntent.enableYSQL;
      params.enableConnectionPooling = userIntent.enableConnectionPooling;
      params.enableYCQL = userIntent.enableYCQL;
      params.enableYCQLAuth = userIntent.enableYCQLAuth;
      params.enableYSQLAuth = userIntent.enableYSQLAuth;
      // Telemetry export config from the primary cluster (master log config is sourced from the
      // ExportTelemetryConfig table, not userIntent).
      params.telemetryConfig = OtelCollectorUtil.getCurrentTelemetryConfig(universe);

      // The software package to install for this cluster.
      params.ybSoftwareVersion = userIntent.ybSoftwareVersion;
      params.setEnableYbc(taskParams().isEnableYbc());
      params.ybcGflags = userIntent.ybcFlags;
      // Set the InstanceType
      params.instanceType = node.cloudInfo.instance_type;
      params.enableNodeToNodeEncrypt = userIntent.enableNodeToNodeEncrypt;
      params.enableClientToNodeEncrypt = userIntent.enableClientToNodeEncrypt;
      params.rootAndClientRootCASame = universe.getUniverseDetails().rootAndClientRootCASame;

      params.allowInsecure = universe.getUniverseDetails().allowInsecure;
      params.setTxnTableWaitCountFlag = universe.getUniverseDetails().setTxnTableWaitCountFlag;
      params.rootCA = universe.getUniverseDetails().rootCA;
      params.setClientRootCA(universe.getUniverseDetails().getClientRootCA());
      params.enableYEDIS = userIntent.enableYEDIS;
      // sshPortOverride, in case the passed imageBundle has a different port
      // configured for the region.
      params.sshPortOverride = node.sshPortOverride;

      // Development testing variable.
      params.itestS3PackagePath = taskParams().itestS3PackagePath;

      UUID custUUID = Customer.get(universe.getCustomerId()).getUuid();
      params.callhomeLevel = CustomerConfig.getCallhomeLevel(custUUID);

      // Add task type
      params.type = UpgradeTaskParams.UpgradeTaskType.GFlags;
      params.setProperty("processType", serverType.toString());
      params.gflags =
          GFlagsUtil.getGFlagsForNode(
              node, serverType, cluster, universe.getUniverseDetails().clusters);
      params.useSystemd = userIntent.useSystemd;
      params.cgroupSize = getCGroupSize(node);
      if (paramsCustomizer != null) {
        paramsCustomizer.accept(params);
      }
      AnsibleConfigureServers task = createTask(AnsibleConfigureServers.class);
      task.initialize(params);
      task.setUserTaskUUID(getUserTaskUUID());
      subTaskGroup.addSubTask(task);
    }

    if (subTaskGroup.getSubTaskCount() > 0) {
      subTaskGroup.setSubTaskGroupType(SubTaskGroupType.UpdatingGFlags);
      getRunnableTask().addSubTaskGroup(subTaskGroup);
    }
    return subTaskGroup;
  }

  public void createConfigureUniverseTasks(
      Cluster primaryCluster,
      @Nullable Collection<NodeDetails> masterNodes,
      @Nullable Collection<NodeDetails> tserverNodes,
      @Nullable Runnable gflagsUpgradeSubtasks) {
    // Wait for a Master Leader to be elected.
    createWaitForMasterLeaderTask().setSubTaskGroupType(SubTaskGroupType.ConfigureUniverse);

    // Update the gflags to set master_join_existing_universe to true.
    if (CollectionUtils.isNotEmpty(masterNodes)
        && primaryCluster.userIntent.getAllCloudTypes().stream()
            .anyMatch(c -> c != CloudType.kubernetes)) {
      createGFlagsOverrideTasks(masterNodes, ServerType.MASTER, null /* param customizer */);
    } else if (gflagsUpgradeSubtasks != null) {
      gflagsUpgradeSubtasks.run();
    }

    // Persist the placement info into the YB master leader.
    createPlacementInfoTask(null /* blacklistNodes */)
        .setSubTaskGroupType(SubTaskGroupType.ConfigureUniverse);

    if (CollectionUtils.isNotEmpty(tserverNodes)) {
      addParallelTasks(
          tserverNodes,
          node -> getWaitForServerReadyTask(node, ServerType.TSERVER),
          WaitForServerReady.class.getSimpleName(),
          SubTaskGroupType.ConfigureUniverse);
      if (primaryCluster.userIntent.enableYSQL) {
        createWaitForServersTasks(tserverNodes, ServerType.YSQLSERVER)
            .setSubTaskGroupType(SubTaskGroupType.ConfigureUniverse);
      }
    }

    // Manage encryption at rest
    SubTaskGroup manageEncryptionKeyTask = createManageEncryptionAtRestTask();
    if (manageEncryptionKeyTask != null) {
      manageEncryptionKeyTask.setSubTaskGroupType(SubTaskGroupType.ConfigureUniverse);
    }

    // Wait for a master leader to hear from all the tservers.
    createWaitForTServerHeartBeatsTask().setSubTaskGroupType(SubTaskGroupType.ConfigureUniverse);

    // Update the DNS entry for all the nodes once, using the primary cluster type.
    createDnsManipulationTask(
            DnsManager.DnsCommandType.Create, false, primaryCluster, Collections.emptySet())
        .setSubTaskGroupType(SubTaskGroupType.ConfigureUniverse);

    // Update the swamper target file.
    createSwamperTargetUpdateTask(false /* removeFile */);

    // Create default redis table.
    checkAndCreateRedisTableTask(primaryCluster);

    // Create read write test table tasks.
    checkAndCreateReadWriteTestTableTask(primaryCluster);

    // Create consistency check table tasks.
    if (confGetter.getConfForScope(getUniverse(), UniverseConfKeys.enableConsistencyCheck)) {
      checkAndCreateConsistencyCheckTableTask(primaryCluster);
    }

    checkAndCreateYbStorageDatabaseTask(primaryCluster);

    // Change admin password for Admin user, as specified.
    checkAndCreateChangeAdminPasswordTask(primaryCluster);

    if (Util.isKubernetesBased(primaryCluster) && taskParams().useNewHelmNamingStyle) {
      // Create Pod Disruption Budget policy for the universe pods using the new Helm naming style.
      createPodDisruptionBudgetPolicyTask(false /* deletePDB */)
          .setSubTaskGroupType(SubTaskGroupType.CreatePodDisruptionBudgetPolicy);
    }
  }

  /**
   * Creates a task list to update tags on the nodes.
   *
   * @param nodes : a collection of nodes that need to be updated.
   * @param deleteTags : csv version of keys of tags to be deleted, if any.
   */
  public void createUpdateInstanceTagsTasks(
      Collection<NodeDetails> nodes, Map<String, String> tagsToSet, String deleteTags) {
    SubTaskGroup subTaskGroup = createSubTaskGroup("InstanceActions");
    Universe universe = getUniverse();
    for (NodeDetails node : nodes) {
      InstanceActions.Params params = new InstanceActions.Params();
      // A v1 edit (and the rollback that reuses its params) may carry only the edited cluster.
      params.userIntent = getUserIntentForNodeOf(universe, node);
      params.type = NodeManager.NodeCommandType.Tags;
      // Add the node name.
      params.nodeName = node.nodeName;
      // Add the universe uuid.
      params.setUniverseUUID(taskParams().getUniverseUUID());
      // Add the az uuid.
      params.azUuid = node.azUuid;
      // Add delete tags info.
      params.deleteTags = deleteTags;
      // Add needed tags.
      params.tags = tagsToSet;

      params.creatingUser = taskParams().creatingUser;
      params.platformUrl = taskParams().platformUrl;

      // Create and add a task for this node.
      InstanceActions task = createTask(InstanceActions.class);
      task.initialize(params);
      subTaskGroup.addSubTask(task);
    }
    subTaskGroup.setSubTaskGroupType(SubTaskGroupType.Provisioning);
    getRunnableTask().addSubTaskGroup(subTaskGroup);
  }

  public SubTaskGroup createUpdateDiskSizeTasks(Collection<NodeDetails> nodes) {
    return createUpdateDiskSizeTasks(nodes, false);
  }

  /**
   * Creates a task list to update the disk size of the nodes.
   *
   * @param nodes : a collection of nodes that need to be updated.
   */
  public SubTaskGroup createUpdateDiskSizeTasks(
      Collection<NodeDetails> nodes, boolean isForceResizeNode) {
    SubTaskGroup subTaskGroup = createSubTaskGroup("InstanceActions");
    for (NodeDetails node : nodes) {
      InstanceActions.Params params = new InstanceActions.Params();
      UserIntent userIntent = taskParams().getClusterByUuid(node.placementUuid).userIntent;
      params.type = NodeManager.NodeCommandType.Disk_Update;
      // Add the node name.
      params.nodeName = node.nodeName;
      // Add device info.
      params.deviceInfo = userIntent.evaluateDeviceInfoForNode(node);
      params.userIntent = userIntent;
      // Set numVolumes if user did not set it
      if (params.deviceInfo.numVolumes == null) {
        params.deviceInfo.numVolumes =
            Universe.getOrBadRequest(taskParams().getUniverseUUID())
                .getCluster(node.placementUuid)
                .userIntent
                .evaluateDeviceInfoForNode(node)
                .numVolumes;
      }

      if (StringUtils.isNotEmpty(node.machineImage)) {
        params.machineImage = node.machineImage;
      }
      // Add the universe uuid.
      params.setUniverseUUID(taskParams().getUniverseUUID());
      // Add the az uuid.
      params.azUuid = node.azUuid;
      // Set the InstanceType.
      params.instanceType = node.cloudInfo.instance_type;
      // Force disk size change.
      params.force = isForceResizeNode;
      // Create and add a task for this node.
      InstanceActions task = createTask(InstanceActions.class);
      task.initialize(params);
      subTaskGroup.addSubTask(task);
    }
    getRunnableTask().addSubTaskGroup(subTaskGroup);
    return subTaskGroup;
  }

  /**
   * Creates a task list to start the tservers on the set of passed in nodes and adds it to the task
   * queue.
   *
   * @param nodes : a collection of nodes that need to be created
   */
  public SubTaskGroup createStartTServersTasks(Collection<NodeDetails> nodes) {
    SubTaskGroup subTaskGroup = createSubTaskGroup("AnsibleClusterServerCtl");
    for (NodeDetails node : nodes) {
      AnsibleClusterServerCtl.Params params = new AnsibleClusterServerCtl.Params();
      UserIntent userIntent = taskParams().getClusterByUuid(node.placementUuid).userIntent;
      // Add the node name.
      params.nodeName = node.nodeName;
      // Add the universe uuid.
      params.setUniverseUUID(taskParams().getUniverseUUID());
      // Add the az uuid.
      params.azUuid = node.azUuid;
      // The service and the command we want to run.
      params.process = "tserver";
      params.command = "start";
      params.placementUuid = node.placementUuid;
      // Set the InstanceType
      params.instanceType = node.cloudInfo.instance_type;
      params.useSystemd = userIntent.useSystemd;
      params.userIntent = userIntent;
      // Create the Ansible task to get the server info.
      AnsibleClusterServerCtl task = createTask(AnsibleClusterServerCtl.class);
      task.initialize(params);
      // Add it to the task list.
      subTaskGroup.addSubTask(task);
    }
    getRunnableTask().addSubTaskGroup(subTaskGroup);
    return subTaskGroup;
  }

  /**
   * Creates a task list to start the yb-controller on the set of passed in nodes and adds it to the
   * task queue.
   *
   * @param nodes : a collection of nodes that need to be created
   */
  public SubTaskGroup createStartYbcTasks(Collection<NodeDetails> nodes) {
    SubTaskGroup subTaskGroup = createSubTaskGroup("AnsibleClusterServerCtl");
    for (NodeDetails node : nodes) {
      UserIntent userIntent = taskParams().getClusterByUuid(node.placementUuid).userIntent;
      AnsibleClusterServerCtl task = createStartYbcTaskForNode(userIntent, node);
      // Add it to the task list.
      subTaskGroup.addSubTask(task);
    }
    getRunnableTask().addSubTaskGroup(subTaskGroup);
    return subTaskGroup;
  }

  public AnsibleClusterServerCtl createStartYbcTaskForNode(
      UserIntent userIntent, NodeDetails node) {
    AnsibleClusterServerCtl.Params params = new AnsibleClusterServerCtl.Params();
    // Add the node name.
    params.nodeName = node.nodeName;
    // Add the universe uuid.
    params.setUniverseUUID(taskParams().getUniverseUUID());
    // Add the az uuid.
    params.azUuid = node.azUuid;
    // The service and the command we want to run.
    params.process = "controller";
    params.command = "start";
    params.placementUuid = node.placementUuid;
    // Set the InstanceType
    params.instanceType = node.cloudInfo.instance_type;
    params.useSystemd = userIntent.useSystemd;
    // sshPortOverride, in case the passed imageBundle has a different port
    // configured for the region.
    params.sshPortOverride = node.sshPortOverride;
    params.userIntent = userIntent;
    // Create the Ansible task to get the server info.
    AnsibleClusterServerCtl task = createTask(AnsibleClusterServerCtl.class);
    task.initialize(params);
    return task;
  }

  @Override
  public SubTaskGroup createWaitForMasterLeaderTask() {
    SubTaskGroup subTaskGroup = createSubTaskGroup("WaitForMasterLeader");
    WaitForMasterLeader task = createTask(WaitForMasterLeader.class);
    WaitForMasterLeader.Params params = new WaitForMasterLeader.Params();
    params.setUniverseUUID(taskParams().getUniverseUUID());
    task.initialize(params);
    subTaskGroup.addSubTask(task);
    getRunnableTask().addSubTaskGroup(subTaskGroup);
    return subTaskGroup;
  }

  protected void fillSetupParamsForNode(
      AnsibleSetupServer.Params params, UserIntent userIntent, NodeDetails node) {
    CloudSpecificInfo cloudInfo = node.cloudInfo;
    params.deviceInfo = userIntent.evaluateDeviceInfoForNode(node);
    // Set the region code.
    params.azUuid = node.azUuid;
    params.placementUuid = node.placementUuid;
    // Add the node name.
    params.nodeName = node.nodeName;
    // Add the universe uuid.
    params.setUniverseUUID(taskParams().getUniverseUUID());
    // Pick one of the subnets in a round robin fashion.
    params.subnetId = cloudInfo.subnet_id;
    // Set the instance type.
    params.instanceType = cloudInfo.instance_type;
    params.machineImage = node.machineImage;
    params.useTimeSync = cloudInfo.useTimeSync;
    // Set the ports to provision a node to use
    params.communicationPorts =
        UniverseTaskParams.CommunicationPorts.exportToCommunicationPorts(node);
    // Whether to install node_exporter on nodes or not.
    params.extraDependencies.installNodeExporter =
        taskParams().extraDependencies.installNodeExporter;
    // Whether to install OpenTelemetry Collector on nodes or not.
    params.otelCollectorEnabled = taskParams().otelCollectorEnabled;
    // Add audit log config from the primary cluster
    Universe universe = Universe.getOrBadRequest(taskParams().getUniverseUUID());
    params.telemetryConfig = OtelCollectorUtil.getCurrentTelemetryConfig(universe);
    // Which user the node exporter service will run as
    params.nodeExporterUser = taskParams().nodeExporterUser;
    // Development testing variable.
    params.remotePackagePath = taskParams().remotePackagePath;
    params.cgroupSize = getCGroupSize(node);
    params.userIntent = userIntent;
  }

  protected void fillCreateParamsForNode(
      UUID providerUUID,
      AnsibleCreateServer.Params params,
      UserIntent userIntent,
      NodeDetails node) {
    CloudSpecificInfo cloudInfo = node.cloudInfo;
    params.deviceInfo = userIntent.evaluateDeviceInfoForNode(node);
    // Set the region code.
    params.azUuid = node.azUuid;
    params.placementUuid = node.placementUuid;
    // Add the node name.
    params.nodeName = node.nodeName;
    // Set the node UUID.
    params.nodeUuid = node.nodeUuid;
    // Add the universe uuid.
    params.setUniverseUUID(taskParams().getUniverseUUID());
    // Pick one of the subnets in a round robin fashion.
    params.subnetId = cloudInfo.subnet_id;
    params.secondarySubnetId = cloudInfo.secondary_subnet_id;
    // Set the instance type.
    params.instanceType = cloudInfo.instance_type;
    // Set the assign public ip param.
    params.assignPublicIP = cloudInfo.assignPublicIP;
    params.assignStaticPublicIP = userIntent.assignStaticPublicIP;
    params.setMachineImage(node.machineImage);
    params.sshUserOverride = node.sshUserOverride;
    params.sshPortOverride = node.sshPortOverride;
    params.setCmkArn(taskParams().getCmkArn());
    params.ipArnString = userIntent.getAwsInstanceProfileForProvider(providerUUID);
    params.useSpotInstance = userIntent.useSpotInstance;
    params.spotPrice = userIntent.spotPrice;
    params.userIntent = userIntent;
  }

  /**
   * Creates a task list for provisioning the list of nodes passed in and adds it to the task queue.
   *
   * @param nodes : a collection of nodes that need to be created
   */
  public SubTaskGroup createSetupServerTasks(
      Collection<NodeDetails> nodes,
      @Nullable Consumer<AnsibleSetupServer.Params> paramsCustomizer) {
    SubTaskGroup subTaskGroup = createSubTaskGroup("AnsibleSetupServer");
    for (NodeDetails node : nodes) {
      Cluster cluster = taskParams().getClusterByUuid(node.placementUuid);
      AnsibleSetupServer.Params params = new AnsibleSetupServer.Params();
      fillSetupParamsForNode(params, cluster.userIntent, node);
      params.useSystemd = cluster.userIntent.useSystemd;
      params.sshUserOverride = node.sshUserOverride;
      params.sshPortOverride = node.sshPortOverride;
      if (paramsCustomizer != null) {
        paramsCustomizer.accept(params);
      }
      // Create the Ansible task to setup the server.
      AnsibleSetupServer ansibleSetupServer = createTask(AnsibleSetupServer.class);
      ansibleSetupServer.initialize(params);
      // Add it to the task list.
      subTaskGroup.addSubTask(ansibleSetupServer);
    }
    getRunnableTask().addSubTaskGroup(subTaskGroup);
    return subTaskGroup;
  }

  public SubTaskGroup createSetupServerTasks(Collection<NodeDetails> nodes) {
    return createSetupServerTasks(nodes, null);
  }

  /**
   * Creates a task list for provisioning the list of nodes passed in and adds it to the task queue.
   *
   * @param nodes : a collection of nodes that need to be created
   */
  public SubTaskGroup createCreateServerTasks(Collection<NodeDetails> nodes) {
    SubTaskGroup subTaskGroup = createSubTaskGroup("AnsibleCreateServer");
    for (NodeDetails node : nodes) {
      Cluster cluster = taskParams().getClusterByUuid(node.placementUuid);
      UserIntent userIntent = cluster.userIntent;
      UUID providerUUID = cluster.getProviderUUIDForNode(node);
      AnsibleCreateServer.Params params = new AnsibleCreateServer.Params();
      fillCreateParamsForNode(providerUUID, params, userIntent, node);
      params.creatingUser = taskParams().creatingUser;
      params.platformUrl = taskParams().platformUrl;
      params.tags = userIntent.getInstanceTagsForProvider(providerUUID);
      // Create the Ansible task to setup the server.
      AnsibleCreateServer ansibleCreateServer = createTask(AnsibleCreateServer.class);
      ansibleCreateServer.initialize(params);
      // Add it to the task list.
      subTaskGroup.addSubTask(ansibleCreateServer);
    }
    getRunnableTask().addSubTaskGroup(subTaskGroup);
    return subTaskGroup;
  }

  /**
   * Fans out per-node {@link ManageCloudFederation} tasks to configure ({@code enabled=true}) or
   * tear down ({@code enabled=false}) cross-cloud federated IAM on the given nodes: a node running
   * on AWS writes to GCS, a node running on GCP writes to S3. Each subtask picks its own direction
   * from the cloud its node actually runs on, so one on-prem universe can mix both. The caller
   * decides when to invoke this: the provider flag at create, the universe's {@code
   * federationConfigured} flag at edit/add-node, or the v2 enable/disable API.
   */
  protected void createConfigureCloudFederationTasks(
      UniverseDefinitionTaskParams.UserIntent userIntent,
      Collection<NodeDetails> nodes,
      boolean enabled) {
    if (nodes == null || nodes.isEmpty()) {
      return;
    }
    Common.CloudType providerCloud = userIntent.providerType;
    // On-prem nodes may run on any cloud; other providers must be a federation source.
    if ((providerCloud != Common.CloudType.onprem
            && !CrossCloudFederationDirections.isSource(providerCloud))
        || !NodeAgentClient.isCloudTypeSupported(providerCloud)) {
      return;
    }
    Provider provider = Provider.getOrBadRequest(UUID.fromString(userIntent.provider));
    // Every configured target is passed down rather than one resolved here: a provider can carry
    // several, and which one a given node needs depends on the cloud that node physically runs on,
    // which ManageCloudFederation only learns when it probes the node.
    List<CrossCloudFederationTarget> targets =
        CloudInfoInterface.getCrossCloudFederationTargets(provider);
    if (enabled && targets.isEmpty()) {
      log.warn(
          "Federated IAM requested on provider {} but no target is configured; skipping",
          provider.getUuid());
      return;
    }

    SubTaskGroup subTaskGroup = createSubTaskGroup("ConfigureCloudFederation");
    for (NodeDetails node : nodes) {
      ManageCloudFederation.Params params = new ManageCloudFederation.Params();
      params.nodeName = node.nodeName;
      params.setUniverseUUID(taskParams().getUniverseUUID());
      params.azUuid = node.azUuid;
      params.targets = targets;
      params.enabled = enabled;
      ManageCloudFederation task = createTask(ManageCloudFederation.class);
      task.initialize(params);
      task.setUserTaskUUID(getUserTaskUUID());
      subTaskGroup.addSubTask(task);
    }
    subTaskGroup.setSubTaskGroupType(SubTaskGroupType.Configuring);
    getRunnableTask().addSubTaskGroup(subTaskGroup);
  }

  /**
   * Creates the task that decides node_exporter's scheme for the whole universe and changes every
   * node if it differs (see {@link ConfigureNodeExporterTls}). Only for tasks that already touch
   * every node, so the change restarts no exporter the user did not expect to be touched. Null when
   * the universe runs no node_exporter that node-agent manages.
   */
  public SubTaskGroup createUpdateNodeExporterTlsTask(Universe universe) {
    UniverseDefinitionTaskParams details = universe.getUniverseDetails();
    if (!details.extraDependencies.installNodeExporter
        || details.clusters.stream()
            .noneMatch(c -> NodeAgentClient.isCloudTypeSupported(c.userIntent.providerType))) {
      return null;
    }
    SubTaskGroup subTaskGroup = createSubTaskGroup("ConfigureNodeExporterTls");
    UniverseTaskParams params = new UniverseTaskParams();
    params.setUniverseUUID(universe.getUniverseUUID());
    ConfigureNodeExporterTls task = createTask(ConfigureNodeExporterTls.class);
    task.initialize(params);
    task.setUserTaskUUID(getUserTaskUUID());
    subTaskGroup.addSubTask(task);
    subTaskGroup.setSubTaskGroupType(SubTaskGroupType.InstallingSoftware);
    getRunnableTask().addSubTaskGroup(subTaskGroup);
    return subTaskGroup;
  }

  /**
   * Persists {@code userIntent.federationConfigured} per cluster. When {@code enabling}, a cluster
   * is marked true iff its provider has federated IAM enabled with an audience (a non-eligible
   * cluster like a GCP read replica stays false); when disabling, all clusters are set false.
   * Enqueue this after the {@link #createConfigureCloudFederationTasks} subtask group so it runs
   * only when every node subtask succeeded (a failed node subtask aborts the task first), so the
   * flag is never left in a partial "true" state.
   */
  protected void createPersistFederationConfiguredTask(boolean enabling) {
    createUpdateUniverseFieldsTask(
            u ->
                u.getUniverseDetails()
                    .clusters
                    .forEach(
                        c -> {
                          boolean configured = false;
                          if (enabling) {
                            Provider p =
                                Provider.getOrBadRequest(UUID.fromString(c.userIntent.provider));
                            configured =
                                !CloudInfoInterface.getCrossCloudFederationTargets(p).isEmpty();
                          }
                          c.userIntent.setFederationConfigured(configured);
                        }))
        .setSubTaskGroupType(SubTaskGroupType.ConfigureUniverse);
  }

  /** True if this universe's primary cluster is (persisted) configured for federated IAM. */
  protected boolean isUniverseFederationConfigured() {
    Cluster primary = getUniverse().getUniverseDetails().getPrimaryCluster();
    return primary != null && primary.userIntent.isFederationConfigured();
  }

  /**
   * Creates a task list to configure the newly provisioned nodes and adds it to the task queue.
   * Includes tasks such as setting up the 'yugabyte' user and installing the passed in software
   * package.
   *
   * @param nodes : a collection of nodes that need to be created
   * @param paramsCustomizer : customizer for AnsibleConfigureServers.Params
   * @return subtask group
   */
  public SubTaskGroup createConfigureServerTasks(
      Collection<NodeDetails> nodes,
      @Nullable Consumer<AnsibleConfigureServers.Params> paramsCustomizer) {
    SubTaskGroup subTaskGroup = createSubTaskGroup("AnsibleConfigureServers");
    for (NodeDetails node : nodes) {
      Cluster cluster = taskParams().getClusterByUuid(node.placementUuid);
      UserIntent userIntent = cluster.userIntent;
      AnsibleConfigureServers.Params params =
          getBaseAnsibleServerTaskParams(
              userIntent, node, null /* processType */, null /* type */, null /* taskSubType */);
      // Set the device information (numVolumes, volumeSize, etc.)
      params.deviceInfo = userIntent.evaluateDeviceInfoForNode(node);
      // Add the node name.
      params.nodeName = node.nodeName;
      // Add the universe uuid.
      params.setUniverseUUID(taskParams().getUniverseUUID());
      // Add the az uuid.
      params.azUuid = node.azUuid;
      params.placementUuid = node.placementUuid;
      // Sets the isMaster field
      params.enableYSQL = userIntent.enableYSQL;
      params.enableConnectionPooling = userIntent.enableConnectionPooling;
      params.enableYCQL = userIntent.enableYCQL;
      params.enableYCQLAuth = userIntent.enableYCQLAuth;
      params.enableYSQLAuth = userIntent.enableYSQLAuth;
      // Add audit log config from the primary cluster
      Universe universe = Universe.getOrBadRequest(taskParams().getUniverseUUID());
      params.telemetryConfig = OtelCollectorUtil.getCurrentTelemetryConfig(universe);
      // Set if this node is a master in shell mode.
      // The software package to install for this cluster.
      params.ybSoftwareVersion = userIntent.ybSoftwareVersion;
      params.setEnableYbc(taskParams().isEnableYbc());
      params.setYbcInstalled(taskParams().isYbcInstalled());
      params.ybcGflags = userIntent.ybcFlags;
      // Set the InstanceType
      params.instanceType = node.cloudInfo.instance_type;
      params.enableNodeToNodeEncrypt = userIntent.enableNodeToNodeEncrypt;
      params.enableClientToNodeEncrypt = userIntent.enableClientToNodeEncrypt;
      params.rootAndClientRootCASame = taskParams().rootAndClientRootCASame;

      params.allowInsecure = taskParams().allowInsecure;
      params.setTxnTableWaitCountFlag = taskParams().setTxnTableWaitCountFlag;
      params.rootCA = taskParams().rootCA;
      params.setClientRootCA(taskParams().getClientRootCA());
      params.enableYEDIS = userIntent.enableYEDIS;
      params.useSystemd = userIntent.useSystemd;
      // sshPortOverride, in case the passed imageBundle has a different port
      // configured for the region.
      params.sshPortOverride = node.sshPortOverride;
      // Whether to install OpenTelemetry Collector on nodes or not.
      params.otelCollectorEnabled = taskParams().otelCollectorEnabled;

      // Development testing variable.
      params.itestS3PackagePath = taskParams().itestS3PackagePath;

      if (paramsCustomizer != null) {
        paramsCustomizer.accept(params);
      }

      UUID custUUID = Customer.get(universe.getCustomerId()).getUuid();

      params.callhomeLevel = CustomerConfig.getCallhomeLevel(custUUID);
      // Set if updating master addresses only.
      if (params.updateMasterAddrsOnly) {
        params.type = UpgradeTaskParams.UpgradeTaskType.GFlags;
        if (params.isMaster) {
          params.setProperty("processType", ServerType.MASTER.toString());
          params.gflags =
              GFlagsUtil.getGFlagsForNode(
                  node,
                  ServerType.MASTER,
                  universe.getUniverseDetails().getClusterByUuid(cluster.uuid),
                  universe.getUniverseDetails().clusters);
        } else {
          params.setProperty("processType", ServerType.TSERVER.toString());
          params.gflags =
              GFlagsUtil.getGFlagsForNode(
                  node,
                  ServerType.TSERVER,
                  universe.getUniverseDetails().getClusterByUuid(cluster.uuid),
                  universe.getUniverseDetails().clusters);
        }
      }
      params.cgroupSize = getCGroupSize(node);
      // Create the Ansible task to get the server info.
      AnsibleConfigureServers task = createTask(AnsibleConfigureServers.class);
      task.initialize(params);
      task.setUserTaskUUID(getUserTaskUUID());
      // Add it to the task list.
      subTaskGroup.addSubTask(task);
    }
    getRunnableTask().addSubTaskGroup(subTaskGroup);
    return subTaskGroup;
  }

  /**
   * Creates a task list for fetching information about the nodes provisioned (such as the ip
   * address) and adds it to the task queue. This is specific to the cloud.
   *
   * @param nodes : a collection of nodes that need to be provisioned
   * @return subtask group
   */
  public SubTaskGroup createServerInfoTasks(Collection<NodeDetails> nodes) {
    SubTaskGroup subTaskGroup = createSubTaskGroup("AnsibleUpdateNodeInfo");
    for (NodeDetails node : nodes) {
      NodeTaskParams params = new NodeTaskParams();
      UserIntent userIntent = taskParams().getClusterByUuid(node.placementUuid).userIntent;
      // Set the device information (numVolumes, volumeSize, etc.)
      params.deviceInfo = userIntent.evaluateDeviceInfoForNode(node);
      // Set the region name to the proper provider code so we can use it in the cloud API calls.
      params.azUuid = node.azUuid;
      params.placementUuid = node.placementUuid;
      // Add the node name.
      params.nodeName = node.nodeName;
      // Set the node UUID.
      params.nodeUuid = node.nodeUuid;
      // Add the universe uuid.
      params.setUniverseUUID(taskParams().getUniverseUUID());
      params.userIntent = userIntent;
      // Create the Ansible task to get the server info.
      AnsibleUpdateNodeInfo ansibleFindCloudHost = createTask(AnsibleUpdateNodeInfo.class);
      ansibleFindCloudHost.initialize(params);
      ansibleFindCloudHost.setUserTaskUUID(getUserTaskUUID());
      // Add it to the task list.
      subTaskGroup.addSubTask(ansibleFindCloudHost);
    }
    getRunnableTask().addSubTaskGroup(subTaskGroup);
    return subTaskGroup;
  }

  /** Verify that the task params are valid. */
  public void verifyParams(UniverseOpType opType) {
    if (taskParams().getUniverseUUID() == null) {
      throw new IllegalArgumentException(getName() + ": universeUUID not set");
    }
    if (taskParams().nodePrefix == null) {
      throw new IllegalArgumentException(getName() + ": nodePrefix not set");
    }
    if (opType == UniverseOpType.CREATE
        && PlacementInfoUtil.getNumMasters(taskParams().nodeDetailsSet) > 0
        && !taskParams().clusters.get(0).userIntent.dedicatedNodes) {
      throw new IllegalStateException("Should not have any masters before create task is run.");
    }

    // TODO(bhavin192): should we have check for useNewHelmNamingStyle
    // being changed later at some point during edit?
    Universe universe = Universe.getOrBadRequest(taskParams().getUniverseUUID());
    UniverseDefinitionTaskParams universeDetails = universe.getUniverseDetails();
    for (Cluster cluster : taskParams().clusters) {
      Cluster univCluster = universeDetails.getClusterByUuid(cluster.uuid);
      if (opType == UniverseOpType.EDIT) {
        for (UUID providerUUID : cluster.userIntent.getAllProviderUUIDs()) {
          Map<String, String> instanceTags =
              cluster.userIntent.getInstanceTagsForProvider(providerUUID);
          if (instanceTags == null) {
            instanceTags = new HashMap<>();
          }
          if (instanceTags.containsKey(NODE_NAME_KEY)) {
            if (univCluster == null) {
              throw new IllegalStateException(
                  "No cluster " + cluster.uuid + " found in " + taskParams().getUniverseUUID());
            }
            Map<String, String> oldInstanceTags =
                univCluster.userIntent.getInstanceTagsForProvider(providerUUID);
            if (oldInstanceTags == null) {
              oldInstanceTags = new HashMap<>();
            }
            if (!Objects.equals(
                instanceTags.get(NODE_NAME_KEY), oldInstanceTags.get(NODE_NAME_KEY))) {
              throw new IllegalArgumentException("'Name' tag value cannot be changed.");
            }
          }
        }
        if (cluster.clusterType == ClusterType.PRIMARY
            && univCluster.userIntent.replicationFactor > cluster.userIntent.replicationFactor) {
          throw new UnsupportedOperationException("Replication factor cannot be decreased.");
        }
      }
      PlacementInfoUtil.verifyNumNodesAndRF(
          cluster.clusterType,
          cluster.userIntent.numNodes,
          cluster.userIntent.replicationFactor,
          opType == UniverseOpType.EDIT && univCluster != null
              ? univCluster.userIntent.replicationFactor
              : null);

      if (Util.isKubernetesBased(cluster)) {
        if (opType == UniverseOpType.EDIT
            && KubernetesUtil.needsFullMove(univCluster, cluster)
            && !KubernetesUtil.isFullMoveSupported(univCluster.userIntent.ybSoftwareVersion)) {
          throw new IllegalStateException("Cannot perform full move in this Kubernetes cluster");
        }
        // Verify kubernetes overrides.
        if (cluster.clusterType == ClusterType.ASYNC) {
          // Readonly cluster should not have kubernetes overrides.
          if (StringUtils.isNotBlank(cluster.userIntent.universeOverrides)
              || cluster.userIntent.azOverrides != null
                  && cluster.userIntent.azOverrides.size() != 0) {
            throw new IllegalArgumentException("Readonly cluster can't have overrides defined");
          }
          if (opType == UniverseOpType.EDIT) {
            // The read replica's services follow the primary cluster's expose service setting.
            Cluster primaryCluster = taskParams().getPrimaryCluster();
            if (primaryCluster == null) { // A read-replica-only edit.
              primaryCluster = universeDetails.getPrimaryCluster();
            }
            ExposingServiceState exposingService = cluster.userIntent.enableExposingService;
            if (exposingService != univCluster.userIntent.enableExposingService
                && exposingService != primaryCluster.userIntent.enableExposingService) {
              throw new IllegalArgumentException(
                  "Readonly cluster's expose service setting follows the primary cluster and"
                      + " can't be changed on its own.");
            }
          }
        } else {
          if (opType == UniverseOpType.EDIT) {
            // During edit universe, overrides can't be changed.
            Map<String, String> curUnivOverrides =
                HelmUtils.flattenMap(
                    HelmUtils.convertYamlToMap(univCluster.userIntent.universeOverrides));
            Map<String, String> curAZsOverrides = univCluster.userIntent.azOverrides;
            Map<String, String> newAZsOverrides = cluster.userIntent.azOverrides;
            if (curAZsOverrides == null) {
              curAZsOverrides = new HashMap<>();
            }
            if (newAZsOverrides == null) {
              newAZsOverrides = new HashMap<>();
            }
            if (curAZsOverrides.size() != newAZsOverrides.size()) {
              throw new IllegalArgumentException(
                  "Kubernetes overrides can't be modified during the edit operation.");
            }

            if (!Sets.difference(curAZsOverrides.keySet(), newAZsOverrides.keySet()).isEmpty()
                || !Sets.difference(newAZsOverrides.keySet(), curAZsOverrides.keySet()).isEmpty()) {
              throw new IllegalArgumentException(
                  "Kubernetes overrides can't be modified during the edit operation.");
            }

            Map<String, String> newUnivOverrides =
                HelmUtils.flattenMap(
                    HelmUtils.convertYamlToMap(cluster.userIntent.universeOverrides));
            if (!curUnivOverrides.equals(newUnivOverrides)) {
              throw new IllegalArgumentException(
                  "Kubernetes overrides can't be modified during the edit operation.");
            }
            for (String az : curAZsOverrides.keySet()) {
              String curAZOverridesStr = curAZsOverrides.get(az);
              Map<String, Object> curAZOverrides = HelmUtils.convertYamlToMap(curAZOverridesStr);
              String newAZOverridesStr = newAZsOverrides.get(az);
              Map<String, Object> newAZOverrides = HelmUtils.convertYamlToMap(newAZOverridesStr);
              if (!curAZOverrides.equals(newAZOverrides)) {
                // The overrides can hold secrets, and this goes to the client and the log.
                throw new IllegalArgumentException(
                    String.format(
                        "Kubernetes overrides can't be modified during the edit operation. "
                            + "For AZ %s, previous overrides: %s, new overrides: %s",
                        az,
                        KubernetesOverridesRedactor.redact(curAZOverridesStr),
                        KubernetesOverridesRedactor.redact(newAZOverridesStr)));
              }
            }
          }
        }

        if (confGetter.getGlobalConf(GlobalConfKeys.usek8sCustomResources)) {
          if (cluster.userIntent.masterK8SNodeResourceSpec != null) {
            final Double cpuCoreCount = cluster.userIntent.masterK8SNodeResourceSpec.cpuCoreCount;
            final Double memoryGib = cluster.userIntent.masterK8SNodeResourceSpec.memoryGib;
            final boolean isCpuCoreCountOutOfRange =
                (cpuCoreCount < UserIntent.MIN_CPU || cpuCoreCount > UserIntent.MAX_CPU);
            final boolean isMemoryGibOutOfRange =
                (memoryGib < UserIntent.MIN_MEMORY || memoryGib > UserIntent.MAX_MEMORY);

            if (isCpuCoreCountOutOfRange || isMemoryGibOutOfRange) {
              throw new IllegalArgumentException(
                  String.format(
                      "CPU/Memory provided is out of range. Values for CPU should be between "
                          + "%.2f and %.2f cores. Custom values for Memory should be between "
                          + "%.2fGiB and %.2fGiB",
                      UserIntent.MIN_CPU,
                      UserIntent.MAX_CPU,
                      UserIntent.MIN_MEMORY,
                      UserIntent.MAX_MEMORY));
            }
          }
        }
      } else {
        // Non k8s universes should not have kubernetes overrides.
        if (StringUtils.isNotBlank(cluster.userIntent.universeOverrides)
            || cluster.userIntent.azOverrides != null
                && cluster.userIntent.azOverrides.size() != 0) {
          throw new IllegalArgumentException(
              "Non kubernetes universe can't have kubernetes overrides defined");
        }
      }
    }
    // Validate kubernetes overrides
    if (universeDetails
        .getPrimaryCluster()
        .userIntent
        .getAllCloudTypes()
        .contains(CloudType.kubernetes)) {
      try {
        KubernetesUtil.validateServiceEndpoints(taskParams(), universe.getConfig());
      } catch (IOException e) {
        throw new RuntimeException("Failed to parse Kubernetes overrides!", e.getCause());
      }
    }
  }

  protected AnsibleConfigureServers.Params createCertUpdateParams(
      UserIntent userIntent,
      NodeDetails node,
      NodeManager.CertRotateAction certRotateAction,
      CertsRotateParams.CertRotationType rootCARotationType,
      CertsRotateParams.CertRotationType clientRootCARotationType) {
    AnsibleConfigureServers.Params params =
        getAnsibleConfigureServerParams(
            node,
            ServerType.TSERVER,
            UpgradeTaskParams.UpgradeTaskType.Certs,
            UpgradeTaskParams.UpgradeTaskSubType.None);
    params.enableNodeToNodeEncrypt = userIntent.enableNodeToNodeEncrypt;
    params.enableClientToNodeEncrypt = userIntent.enableClientToNodeEncrypt;
    params.rootCA = taskParams().rootCA;
    params.setClientRootCA(taskParams().getClientRootCA());
    params.rootAndClientRootCASame = taskParams().rootAndClientRootCASame;
    params.rootCARotationType = rootCARotationType;
    params.clientRootCARotationType = clientRootCARotationType;
    params.certRotateAction = certRotateAction;
    return params;
  }

  protected void createCertUpdateTasks(
      Collection<NodeDetails> nodes,
      NodeManager.CertRotateAction certRotateAction,
      SubTaskGroupType subTaskGroupType,
      CertsRotateParams.CertRotationType rootCARotationType,
      CertsRotateParams.CertRotationType clientRootCARotationType) {
    createCertUpdateTasks(
        nodes,
        certRotateAction,
        subTaskGroupType,
        rootCARotationType,
        clientRootCARotationType,
        params -> {});
  }

  protected void createCertUpdateTasks(
      Collection<NodeDetails> nodes,
      NodeManager.CertRotateAction certRotateAction,
      SubTaskGroupType subTaskGroupType,
      CertsRotateParams.CertRotationType rootCARotationType,
      CertsRotateParams.CertRotationType clientRootCARotationType,
      Consumer<AnsibleConfigureServers.Params> paramsCustomizer) {
    String subGroupDescription =
        String.format(
            "AnsibleConfigureServers (%s) for: %s", subTaskGroupType, taskParams().nodePrefix);
    SubTaskGroup subTaskGroup = createSubTaskGroup(subGroupDescription);
    UserIntent userIntent = getStoredUserIntent();

    for (NodeDetails node : nodes) {
      AnsibleConfigureServers.Params params =
          createCertUpdateParams(
              userIntent, node, certRotateAction, rootCARotationType, clientRootCARotationType);
      paramsCustomizer.accept(params);
      AnsibleConfigureServers task = createTask(AnsibleConfigureServers.class);
      task.initialize(params);
      task.setUserTaskUUID(getUserTaskUUID());
      subTaskGroup.addSubTask(task);
    }
    subTaskGroup.setSubTaskGroupType(subTaskGroupType);
    getRunnableTask().addSubTaskGroup(subTaskGroup);
  }

  protected void createYbcUpdateCertDirsTask(
      List<NodeDetails> nodes, SubTaskGroupType subTaskGroupType) {
    String subGroupDescription =
        String.format(
            "AnsibleConfigureServers (%s) for: %s", subTaskGroupType, taskParams().nodePrefix);
    SubTaskGroup subTaskGroup = createSubTaskGroup(subGroupDescription);
    UserIntent userIntent = getStoredUserIntent();

    for (NodeDetails node : nodes) {
      AnsibleConfigureServers.Params params =
          createUpdateCertDirParams(userIntent, node, ServerType.CONTROLLER);
      AnsibleConfigureServers task = createTask(AnsibleConfigureServers.class);
      task.initialize(params);
      task.setUserTaskUUID(getUserTaskUUID());
      subTaskGroup.addSubTask(task);
    }
    subTaskGroup.setSubTaskGroupType(subTaskGroupType);
    getRunnableTask().addSubTaskGroup(subTaskGroup);
  }

  protected void createUpdateCertDirsTask(
      Collection<NodeDetails> nodes, ServerType serverType, SubTaskGroupType subTaskGroupType) {
    String subGroupDescription =
        String.format(
            "AnsibleConfigureServers (%s) for: %s", subTaskGroupType, taskParams().nodePrefix);
    SubTaskGroup subTaskGroup = createSubTaskGroup(subGroupDescription);
    UserIntent userIntent = getStoredUserIntent();

    for (NodeDetails node : nodes) {
      AnsibleConfigureServers.Params params =
          createUpdateCertDirParams(userIntent, node, serverType);
      AnsibleConfigureServers task = createTask(AnsibleConfigureServers.class);
      task.initialize(params);
      task.setUserTaskUUID(getUserTaskUUID());
      subTaskGroup.addSubTask(task);
    }
    subTaskGroup.setSubTaskGroupType(subTaskGroupType);
    getRunnableTask().addSubTaskGroup(subTaskGroup);
  }

  protected AnsibleConfigureServers.Params createUpdateCertDirParams(
      UserIntent userIntent, NodeDetails node, ServerType serverType) {
    AnsibleConfigureServers.Params params =
        getAnsibleConfigureServerParams(
            node,
            serverType,
            UpgradeTaskParams.UpgradeTaskType.Certs,
            UpgradeTaskParams.UpgradeTaskSubType.None);
    params.enableNodeToNodeEncrypt = userIntent.enableNodeToNodeEncrypt;
    params.enableClientToNodeEncrypt = userIntent.enableClientToNodeEncrypt;
    params.rootAndClientRootCASame = taskParams().rootAndClientRootCASame;
    params.certRotateAction = NodeManager.CertRotateAction.UPDATE_CERT_DIRS;
    return params;
  }

  protected UniverseSetTlsParams.Params createSetTlsParams(SubTaskGroupType subTaskGroupType) {
    UserIntent userIntent = getStoredUserIntent();
    UniverseSetTlsParams.Params params = new UniverseSetTlsParams.Params();
    params.setUniverseUUID(taskParams().getUniverseUUID());
    params.enableNodeToNodeEncrypt = userIntent.enableNodeToNodeEncrypt;
    params.enableClientToNodeEncrypt = userIntent.enableClientToNodeEncrypt;
    params.allowInsecure = getUniverse().getUniverseDetails().allowInsecure;
    params.rootCA = taskParams().rootCA;
    params.clientRootCA = taskParams().getClientRootCA();
    params.rootAndClientRootCASame = taskParams().rootAndClientRootCASame;
    return params;
  }

  protected SubTaskGroup createUniverseSetTlsParamsTask(SubTaskGroupType subTaskGroupType) {
    SubTaskGroup subTaskGroup = createSubTaskGroup("UniverseSetTlsParams");
    UniverseSetTlsParams.Params params = createSetTlsParams(subTaskGroupType);

    UniverseSetTlsParams task = createTask(UniverseSetTlsParams.class);
    task.initialize(params);
    subTaskGroup.addSubTask(task);
    subTaskGroup.setSubTaskGroupType(subTaskGroupType);
    getRunnableTask().addSubTaskGroup(subTaskGroup);
    return subTaskGroup;
  }

  protected LinkedHashSet<NodeDetails> toOrderedSet(
      Pair<List<NodeDetails>, List<NodeDetails>> nodes) {
    LinkedHashSet<NodeDetails> nodeSet = new LinkedHashSet<>();
    nodeSet.addAll(nodes.getLeft());
    nodeSet.addAll(nodes.getRight());
    return nodeSet;
  }

  protected void createCertUpdateTasks(
      List<NodeDetails> masters,
      List<NodeDetails> tservers,
      SubTaskGroupType subTaskGroupType,
      CertsRotateParams.CertRotationType rootCARotationType,
      CertsRotateParams.CertRotationType clientRootCARotationType) {
    // Copy new server certs to all nodes
    createCertUpdateTasks(
        toOrderedSet(Pair.of(masters, tservers)),
        NodeManager.CertRotateAction.ROTATE_CERTS,
        subTaskGroupType,
        rootCARotationType,
        clientRootCARotationType);
    // Update gflags of cert directories
    createUpdateCertDirsTask(masters, ServerType.MASTER, subTaskGroupType);
    createUpdateCertDirsTask(tservers, ServerType.TSERVER, subTaskGroupType);

    if (taskParams().isYbcInstalled()) {
      createYbcUpdateCertDirsTask(tservers, subTaskGroupType);
    }
  }

  protected void createMasterInfoUpdateTask(
      Universe universe, @Nullable NodeDetails addedMasterNode, @Nullable NodeDetails stoppedNode) {
    createMasterInfoUpdateTask(
        universe,
        addedMasterNode,
        stoppedNode,
        false /* ignoreError */,
        false /* keepTserverRunning */);
  }

  /*
   * Setup a configure task to update the masters list in the conf files of all
   * tservers and masters.
   */
  protected void createMasterInfoUpdateTask(
      Universe universe,
      @Nullable NodeDetails addedMasterNode,
      @Nullable NodeDetails stoppedNode,
      boolean ignoreError,
      boolean keepTserverRunning) {
    Set<NodeDetails> tserverNodes = new HashSet<>(universe.getTServers());
    Set<NodeDetails> masterNodes = new HashSet<>(universe.getMasters());

    if (addedMasterNode != null) {
      // Include this newly added master node which may not yet have isMaster set to true.
      masterNodes.add(addedMasterNode);
      if (addedMasterNode.isTserver) {
        // It is also a tserver.
        tserverNodes.add(addedMasterNode);
      }
    }
    // Remove the stopped node from the update.
    if (stoppedNode != null) {
      if (!keepTserverRunning) {
        tserverNodes.remove(stoppedNode);
      }
      masterNodes.remove(stoppedNode);
    }
    createMasterAddressUpdateTask(universe, masterNodes, tserverNodes, ignoreError);

    // Update the master addresses on the target universes whose source universe belongs to
    // this task.
    createXClusterConfigUpdateMasterAddressesTask();
  }

  /*
   * Setup a configure task to update the masters list in the conf files of the given
   * tservers and masters.
   */
  protected void createMasterAddressUpdateTask(
      Universe universe,
      Collection<NodeDetails> masterNodes,
      Collection<NodeDetails> tserverNodes,
      boolean ignoreError) {
    BiFunction<ITask, Throwable, Throwable> failedMasterAddrUpdateHandler =
        (t, th) -> {
          if (ignoreError && th != null) {
            JsonNode jNode = t.getTaskParams().get("nodeName");
            if (jNode != null && !jNode.isNull()) {
              String nodeName = jNode.asText();
              log.debug("Setting auto-sync master addresses to true for node {}", nodeName);
              Universe.saveDetails(
                  universe.getUniverseUUID(),
                  u -> {
                    NodeDetails node = u.getNode(nodeName);
                    if (node != null) {
                      node.autoSyncMasterAddrs = true;
                    }
                  });
            }
            // Return null to make the subtask succeed.
            return null;
          }
          return th;
        };
    // Configure the tservers to update the masters addresses in their conf files.
    if (CollectionUtils.isNotEmpty(tserverNodes)) {
      createConfigureServerTasks(
              tserverNodes,
              params -> {
                params.updateMasterAddrsOnly = true;
                params.masterAddrsOverride = getOrCreateExecutionContext().getMasterAddrsSupplier();
              })
          .setSubTaskGroupType(SubTaskGroupType.UpdatingGFlags)
          .setAfterTaskRunHandler(failedMasterAddrUpdateHandler);
    }
    // Configure the masters to update the masters addresses in their conf files.
    if (CollectionUtils.isNotEmpty(masterNodes)) {
      createConfigureServerTasks(
              masterNodes,
              params -> {
                params.updateMasterAddrsOnly = true;
                params.isMaster = true;
                params.masterAddrsOverride = getOrCreateExecutionContext().getMasterAddrsSupplier();
              })
          .setSubTaskGroupType(SubTaskGroupType.UpdatingGFlags)
          .setAfterTaskRunHandler(failedMasterAddrUpdateHandler);
    }
    // Update the master addresses in memory.
    if (CollectionUtils.isNotEmpty(tserverNodes)) {
      createUpdateMasterAddrsInMemoryTasks(tserverNodes, ServerType.TSERVER)
          .setSubTaskGroupType(SubTaskGroupType.UpdatingGFlags)
          .setAfterTaskRunHandler(failedMasterAddrUpdateHandler);
    }
    // Update the master addresses in memory.
    if (CollectionUtils.isNotEmpty(masterNodes)) {
      createUpdateMasterAddrsInMemoryTasks(masterNodes, ServerType.MASTER)
          .setSubTaskGroupType(SubTaskGroupType.UpdatingGFlags)
          .setAfterTaskRunHandler(failedMasterAddrUpdateHandler);
    }
  }

  /** Sets the task params from the DB. */
  public void fetchTaskDetailsFromDB() {
    TaskInfo taskInfo = TaskInfo.getOrBadRequest(getUserTaskUUID());
    taskParams = Json.fromJson(taskInfo.getTaskParams(), UniverseDefinitionTaskParams.class);
  }

  /**
   * Update the task details for the task info in the DB. This is used during freezing in
   * transaction.
   *
   * @param taskParams the given task params(details).
   */
  public void updateTaskDetailsInDB(UniverseDefinitionTaskParams taskParams) {
    getRunnableTask()
        .setTaskParams(RedactingService.filterSecretFieldsForStorage(Json.toJson(taskParams)));
  }

  /**
   * Returns nodes from a given set of nodes that belong to a given cluster.
   *
   * @param uuid the cluster UUID.
   * @param nodes the given nodes.
   * @return
   */
  public static Set<NodeDetails> getNodesInCluster(UUID uuid, Collection<NodeDetails> nodes) {
    return nodes.stream().filter(n -> n.isInPlacement(uuid)).collect(Collectors.toSet());
  }

  // Create preflight node check tasks for on-prem nodes in the clusters and add them to the
  // SubTaskGroup.
  protected void createPreflightNodeCheckTasks(
      Collection<Cluster> clusters,
      Set<NodeDetails> nodesToBeProvisioned,
      @Nullable UUID rootCA,
      @Nullable UUID clientRootCA) {
    doInPrecheckSubTaskGroup(
        "PreflightNodeCheck",
        subTaskGroup -> {
          clusters.stream()
              .forEach(
                  cluster -> {
                    nodesToBeProvisioned.stream()
                        .filter(n -> cluster.getProviderCloudType(n) == CloudType.onprem)
                        .filter(node -> cluster.uuid.equals(node.placementUuid))
                        .forEach(
                            node -> {
                              PreflightNodeCheck.Params params = new PreflightNodeCheck.Params();
                              UserIntent userIntent = cluster.userIntent;
                              params.nodeName = node.nodeName;
                              params.nodeUuid = node.nodeUuid;
                              params.deviceInfo = userIntent.evaluateDeviceInfoForNode(node);
                              params.azUuid = node.azUuid;
                              params.placementUuid = node.placementUuid;
                              params.isMaster = node.isMaster;
                              params.isTserver = node.isTserver;
                              params.setUniverseUUID(taskParams().getUniverseUUID());
                              params.rootCA = rootCA;
                              params.userIntent = userIntent;
                              params.setClientRootCA(clientRootCA);
                              UniverseTaskParams.CommunicationPorts.exportToCommunicationPorts(
                                  params.communicationPorts, node);
                              params.extraDependencies.installNodeExporter =
                                  taskParams().extraDependencies.installNodeExporter;
                              PreflightNodeCheck task = createTask(PreflightNodeCheck.class);
                              task.initialize(params);
                              subTaskGroup.addSubTask(task);
                            });
                  });
        });
  }

  /**
   * Create preflight node check tasks for on-prem nodes in the clusters if the nodes are in
   * ToBeAdded state.
   *
   * @param universe the universe
   * @param clusters the clusters
   */
  public void createPreflightNodeCheckTasks(Universe universe, Collection<Cluster> clusters) {
    Set<NodeDetails> nodesToProvision =
        Util.filterByProviderType(
            PlacementInfoUtil.getNodesToProvision(taskParams().nodeDetailsSet),
            clusters,
            CloudType.onprem);
    if (CollectionUtils.isNotEmpty(nodesToProvision)) {
      createPreflightNodeCheckTasks(
          clusters, nodesToProvision, null /*rootCA*/, null /*clientRootCA*/);
    }
    Set<NodeDetails> nodesToBeRemoved =
        Util.filterByProviderType(
            PlacementInfoUtil.getNodesToBeRemoved(taskParams().nodeDetailsSet),
            clusters,
            CloudType.onprem);
    if (CollectionUtils.isNotEmpty(nodesToBeRemoved)) {
      for (NodeDetails node : nodesToBeRemoved) {
        NodeDetails universeNode = universe.getNode(node.nodeName);
        if (universeNode == null) {
          log.warn(
              "Node {} is not found in the universe {}", node.nodeName, universe.getUniverseUUID());
          continue;
        }
        NodeInstance.maybeGetByName(universeNode.nodeName, universeNode.nodeUuid)
            .orElseThrow(
                () ->
                    new PlatformServiceException(
                        BAD_REQUEST,
                        String.format(
                            "Node instance %s with UUID %s does not exist",
                            node.nodeName, node.nodeUuid)));
      }
    }
  }

  /**
   * Create preflight node check to check certificateConfig for on-prem nodes in the universe
   *
   * @param clusters the clusters
   * @param nodesToBeProvisioned the nodes to be provisioned
   * @param rootCA the rootCA UUID (Null if not required)
   * @param clientRootCA the clientRootCA UUID (Null if not required)
   */
  public void createCheckCertificateConfigTask(
      Collection<Cluster> clusters,
      Set<NodeDetails> nodes,
      @Nullable UUID rootCA,
      @Nullable UUID clientRootCA,
      boolean enableClientToNodeEncrypt,
      @Nullable String sshUserOverride) {
    // If both rootCA and clientRootCA are empty, then we don't need to check the certificate config
    // simply return.
    boolean rootCAisValidCustomCertHostPath =
        (rootCA != null
            && CertificateInfo.get(rootCA).getCertType() == CertConfigType.CustomCertHostPath);
    boolean clientRootCAisValidCustomCertHostPath =
        (clientRootCA != null
            && CertificateInfo.get(clientRootCA).getCertType()
                == CertConfigType.CustomCertHostPath);
    // If both certs are null, or not of type CustomCertHostPath, skip validation
    if (!rootCAisValidCustomCertHostPath && !clientRootCAisValidCustomCertHostPath) {
      return;
    }
    // Skip if yb.tls.skip_cert_validation is set to ALL
    NodeManager.SkipCertValidationType skipType =
        confGetter.getConfForScope(getUniverse(), UniverseConfKeys.tlsSkipCertValidation);
    if (skipType == NodeManager.SkipCertValidationType.ALL) {
      log.info(
          "Skipping certificate validation as it is disabled."
              + " Set yb.tls.skip_cert_validation"
              + " to NONE OR HOSTNAME to enable it back.");
      return;
    }

    boolean skipHostNameCheck = skipType == NodeManager.SkipCertValidationType.HOSTNAME;
    Consumer<SubTaskGroup> certConfigCheckTaskConsumer =
        subTaskGroup -> {
          clusters.stream()
              .forEach(
                  cluster -> {
                    nodes.stream()
                        .filter(n -> cluster.getProviderCloudType(n) == CloudType.onprem)
                        .filter(node -> cluster.uuid.equals(node.placementUuid))
                        .forEach(
                            node -> {
                              CheckCertificateConfig task =
                                  createTask(CheckCertificateConfig.class);
                              CheckCertificateConfig.Params params =
                                  new CheckCertificateConfig.Params();
                              params.userIntent = cluster.userIntent;
                              params.nodeName = node.nodeName;
                              params.nodeUuid = node.nodeUuid;
                              params.azUuid =
                                  node.azUuid; // Required for using getProvider() in task.
                              params.placementUuid =
                                  node.placementUuid; // Required for getting gFlags.
                              params.setUniverseUUID(taskParams().getUniverseUUID());
                              params.rootAndClientRootCASame =
                                  enableClientToNodeEncrypt
                                      && taskParams()
                                          .rootAndClientRootCASame; // Required till we fix
                              // PLAT-14979
                              params.rootCA = rootCA;
                              params.setClientRootCA(clientRootCA);
                              params.SkipHostNameCheck = skipHostNameCheck;
                              // If ssh user is passed, then always use that
                              if (StringUtils.isNotBlank(sshUserOverride)) {
                                params.sshUserOverride = sshUserOverride;
                              }
                              task.initialize(params);
                              subTaskGroup.addSubTask(task);
                            });
                  });
        };
    doInPrecheckSubTaskGroup("CheckCertificateConfig", certConfigCheckTaskConsumer);
  }

  /**
   * Create check certificate config tasks for on-prem nodes in the clusters if the nodes are in
   * ToBeAdded state.
   *
   * @param universe the universe to which the clusters belong.
   * @param clusters the clusters.
   */
  public void createCheckCertificateConfigTask(Universe universe, Collection<Cluster> clusters) {
    log.info("Checking certificate config for on-prem nodes in the universe.");
    UUID rootCA =
        EncryptionInTransitUtil.isRootCARequired(universe.getUniverseDetails())
            ? taskParams().rootCA
            : null;
    UUID clientRootCA =
        EncryptionInTransitUtil.isClientRootCARequired(universe.getUniverseDetails())
            ? taskParams().getClientRootCA()
            : null;
    // If both rootCA and clientRootCA are empty, then we don't need to check the certificate
    // config.
    if (rootCA == null && clientRootCA == null) {
      return;
    }

    Set<NodeDetails> nodesToProvision =
        Util.filterByProviderType(
            PlacementInfoUtil.getNodesToProvision(taskParams().nodeDetailsSet),
            clusters,
            CloudType.onprem);
    if (CollectionUtils.isNotEmpty(nodesToProvision)) {
      boolean enableClientToNodeEncrypt =
          universe.getUniverseDetails().getPrimaryCluster().userIntent.enableClientToNodeEncrypt;
      createCheckCertificateConfigTask(
          clusters, nodesToProvision, rootCA, clientRootCA, enableClientToNodeEncrypt, null);
    }
  }

  /**
   * Creates the hook tasks (pre/post NodeProvision) based on the triggerType specified.
   *
   * @param nodes a collection of nodes to be processed.
   * @param triggerType triggerType for the nodes.
   */
  public void createHookProvisionTask(Collection<NodeDetails> nodes, TriggerType triggerType) {
    HookInserter.addHookTrigger(triggerType, this, taskParams(), nodes);
  }

  /**
   * Creates a task to copy the node-agent package on the DB node.
   *
   * @param nodes a collection of nodes to be processed.
   */
  public SubTaskGroup createSetupYNPTask(Universe universe, Collection<NodeDetails> nodes) {
    Function<NodeDetails, Provider> providerGetter = Util.getProviderGetter(universe);
    SubTaskGroup subTaskGroup =
        createSubTaskGroup(SetupYNP.class.getSimpleName(), SubTaskGroupType.Provisioning);
    String installPath = confGetter.getGlobalConf(GlobalConfKeys.nodeAgentInstallPath);
    if (!new File(installPath).isAbsolute()) {
      String errMsg = String.format("Node agent installation path %s is invalid", installPath);
      log.error(errMsg);
      throw new IllegalArgumentException(errMsg);
    }
    Customer customer = Customer.get(universe.getCustomerId());
    nodes.forEach(
        n -> {
          SetupYNP.Params params = new SetupYNP.Params();
          params.userIntent = getUpdatedUserIntent(n.placementUuid);
          Provider provider = providerGetter.apply(n);
          if (imageBundleUtil != null) {
            params.sshUser =
                imageBundleUtil.findEffectiveSshUser(provider, universe, params.userIntent, n);
          }
          params.nodeName = n.nodeName;
          params.azUuid = n.azUuid;
          params.customerUuid = customer.getUuid();
          params.setUniverseUUID(universe.getUniverseUUID());
          params.nodeAgentInstallDir = installPath;
          params.sudoAccess = true;
          if (StringUtils.isNotEmpty(n.sshUserOverride)) {
            params.sshUser = n.sshUserOverride;
          }
          SetupYNP task = createTask(SetupYNP.class);
          task.initialize(params);
          subTaskGroup.addSubTask(task);
        });
    if (subTaskGroup.getSubTaskCount() > 0) {
      getRunnableTask().addSubTaskGroup(subTaskGroup);
    }
    return subTaskGroup;
  }

  protected SubTaskGroup createWaitForClockSyncTasks(
      Universe universe,
      Collection<NodeDetails> nodes,
      long acceptableClockSkewNs,
      long subtaskTimeoutMs) {
    SubTaskGroup subTaskGroup = createSubTaskGroup("WaitForClockSync");
    for (NodeDetails node : nodes) {
      WaitForClockSync.Params waitForClockSyncParams = new WaitForClockSync.Params();
      waitForClockSyncParams.setUniverseUUID(universe.getUniverseUUID());
      waitForClockSyncParams.nodeName = node.nodeName;
      waitForClockSyncParams.acceptableClockSkewNs = acceptableClockSkewNs;
      waitForClockSyncParams.subtaskTimeoutMs = subtaskTimeoutMs;
      waitForClockSyncParams.userIntent = getUpdatedUserIntent(node.placementUuid);

      WaitForClockSync waitForClockSyncTask = createTask(WaitForClockSync.class);
      waitForClockSyncTask.initialize(waitForClockSyncParams);
      subTaskGroup.addSubTask(waitForClockSyncTask);
    }
    getRunnableTask().addSubTaskGroup(subTaskGroup);
    return subTaskGroup;
  }

  protected SubTaskGroup createWaitForClockSyncTasks(
      Universe universe, Collection<NodeDetails> nodes) {
    return createWaitForClockSyncTasks(
        universe,
        nodes,
        this.confGetter
            .getGlobalConf(GlobalConfKeys.waitForClockSyncMaxAcceptableClockSkew)
            .toNanos(),
        this.confGetter.getGlobalConf(GlobalConfKeys.waitForClockSyncTimeout).toMillis());
  }

  /**
   * Creates a task to do the provisioning via YNP.
   *
   * @param nodes a collection of nodes to be processed.
   */
  public SubTaskGroup createYNPProvisioningTask(
      Universe universe,
      Collection<NodeDetails> nodes,
      BiConsumer<NodeDetails, YNPProvisioning.Params> paramsCustomizer) {
    Function<NodeDetails, Provider> providerGetter = Util.getProviderGetter(universe);
    SubTaskGroup subTaskGroup =
        createSubTaskGroup(YNPProvisioning.class.getSimpleName(), SubTaskGroupType.Provisioning);
    String installPath = confGetter.getGlobalConf(GlobalConfKeys.nodeAgentInstallPath);
    if (!new File(installPath).isAbsolute()) {
      String errMsg = String.format("Node agent installation path %s is invalid", installPath);
      log.error(errMsg);
      throw new IllegalArgumentException(errMsg);
    }
    Customer customer = Customer.get(universe.getCustomerId());
    nodes.forEach(
        n -> {
          UserIntent userIntent = getUpdatedUserIntent(n.placementUuid);
          YNPProvisioning.Params params = new YNPProvisioning.Params();
          params.deviceInfo = userIntent.evaluateDeviceInfoForNode(n);
          Provider provider = providerGetter.apply(n);
          if (imageBundleUtil != null) {
            params.sshUser =
                imageBundleUtil.findEffectiveSshUser(provider, universe, userIntent, n);
          }
          params.deviceInfo = userIntent.evaluateDeviceInfoForNode(n);
          params.nodeName = n.nodeName;
          params.azUuid = n.azUuid;
          params.customerUuid = customer.getUuid();
          params.setUniverseUUID(universe.getUniverseUUID());
          params.nodeAgentInstallDir = installPath;
          params.remotePackagePath = taskParams().remotePackagePath;
          if (StringUtils.isNotEmpty(n.sshUserOverride)) {
            params.sshUser = n.sshUserOverride;
          }
          params.userIntent = userIntent;
          paramsCustomizer.accept(n, params);
          YNPProvisioning task = createTask(YNPProvisioning.class);
          task.initialize(params);
          subTaskGroup.addSubTask(task);
        });
    if (subTaskGroup.getSubTaskCount() > 0) {
      getRunnableTask().addSubTaskGroup(subTaskGroup);
    }
    return subTaskGroup;
  }

  /**
   * Checks if the DB software should be installed based on the custom image properties.
   *
   * @param universe the universe.
   * @param ignoreUseCustomImageConfig flag which is used only when vmUpgradeTaskType is not set.
   * @param vmUpgradeTaskType VM image upgrade type if set.
   * @return true if software needs to be installed else false.
   */
  public boolean shouldInstallDbSoftware(
      Universe universe,
      boolean ignoreUseCustomImageConfig,
      @Nullable VmUpgradeTaskType vmUpgradeTaskType) {
    // This is ported from NodeManager.
    if (vmUpgradeTaskType == VmUpgradeTaskType.VmUpgradeWithCustomImages) {
      return false;
    }
    if (vmUpgradeTaskType == VmUpgradeTaskType.None
        && !ignoreUseCustomImageConfig
        && universe
            .getConfig()
            .getOrDefault(Universe.USE_CUSTOM_IMAGE, "false")
            .equalsIgnoreCase("true")) {
      return false;
    }
    return true;
  }

  /**
   * Whether the node's instance is a cloud VM that YBA creates and destroys. Only on public clouds:
   * onprem nodes are pre-existing hardware, and kubernetes and local never go through instance
   * destroy.
   */
  protected static boolean isCloudInstanceNode(Universe universe, NodeDetails node) {
    return universe.getCluster(node.placementUuid).getProviderCloudType(node).isPublicCloud();
  }

  /**
   * Creates subtasks to create a set of server nodes. As the tasks are not idempotent, node states
   * are checked to determine if some tasks must be run or skipped. This state checking is ignored
   * if ignoreNodeStatus is true.
   *
   * @param universe universe to which the nodes belong.
   * @param nodesToBeCreated nodes to be created.
   * @param ignoreNodeStatus ignore checking node status before creating subtasks if it is set.
   * @param setupParamsCustomizer callback to customize params.
   * @return true if any of the subtasks are executed or ignoreNodeStatus is true.
   */
  public boolean createCreateNodeTasks(
      Universe universe,
      Set<NodeDetails> nodesToBeCreated,
      boolean ignoreNodeStatus,
      @Nullable Consumer<AnsibleSetupServer.Params> setupParamsCustomizer) {
    boolean isUniverseManuallyProvisioned = Util.isOnPremManualProvisioning(universe);
    // Determine the starting state of the nodes and invoke the callback if
    // ignoreNodeStatus is not set.
    boolean isNextFallThrough =
        applyOnNodesWithStatus(
            universe,
            nodesToBeCreated,
            ignoreNodeStatus,
            NodeStatus.builder().nodeState(NodeState.ToBeAdded).build(),
            filteredNodes -> {
              createSetNodeStatusTasks(
                      filteredNodes, NodeStatus.builder().nodeState(NodeState.Adding).build())
                  .setSubTaskGroupType(SubTaskGroupType.Provisioning);
            });

    // Create the node or wait for SSH connection on existing instance from cloud provider.
    isNextFallThrough =
        applyOnNodesWithStatus(
            universe,
            nodesToBeCreated,
            isNextFallThrough,
            NodeStatus.builder().nodeState(NodeState.Adding).build(),
            filteredNodes -> {
              // An instance behind a node still in Adding state is a leftover from an attempt
              // that did not finish, and its state cannot be trusted, so destroy it and create
              // again rather than adopt it. The destroy is always planned, never only on a retry:
              // YBA requires a retried task to plan the same subtasks as the original, and it is
              // a no-op when there is no instance. Public clouds only: onprem nodes are
              // pre-existing hardware, and kubernetes and local never go through instance destroy.
              Set<NodeDetails> leftoverNodes =
                  filteredNodes.stream()
                      .filter(n -> isCloudInstanceNode(universe, n))
                      .collect(Collectors.toSet());
              if (!leftoverNodes.isEmpty()) {
                // isForceDelete stays false: creating on top of a cleanup that silently failed is
                // the class of bug this exists to remove. skipUpdateNodeState keeps the node in
                // Adding for the create that follows - letting it reach Terminated would make a
                // mid-task restart skip the node, since applyOnNodesWithStatus filters on the
                // persisted status.
                createDestroyServerTasks(
                        universe,
                        leftoverNodes,
                        n -> false /* isForceDelete */,
                        false /* deleteNode */,
                        true /* deleteRootVolumes */,
                        true /* skipDestroyPrecheck */,
                        true /* skipUpdateNodeState */)
                    .setSubTaskGroupType(SubTaskGroupType.Provisioning);
              }
              createCreateServerTasks(filteredNodes)
                  .setSubTaskGroupType(SubTaskGroupType.Provisioning);
            });

    //  Get and update node instance details of node into our DB, mark node as 'provisioned'.
    // Includes public IP address and private IP address if applicable and others.
    isNextFallThrough =
        applyOnNodesWithStatus(
            universe,
            nodesToBeCreated,
            isNextFallThrough,
            NodeStatus.builder().nodeState(NodeState.InstanceCreated).build(),
            filteredNodes -> {
              createServerInfoTasks(filteredNodes)
                  .setSubTaskGroupType(SubTaskGroupType.Provisioning);
            });
    boolean isLocal =
        universe
            .getUniverseDetails()
            .getPrimaryCluster()
            .userIntent
            .getAllCloudTypes()
            .contains(CloudType.local);
    // Install tools like Node-Exporter, Chrony and config changes like SSH ports, home dir.
    isNextFallThrough =
        applyOnNodesWithStatus(
            universe,
            nodesToBeCreated,
            isNextFallThrough,
            NodeStatus.builder().nodeState(NodeState.Provisioned).build(),
            filteredNodes -> {
              createHookProvisionTask(filteredNodes, TriggerType.PreNodeProvision);
              if (!isLocal && !isUniverseManuallyProvisioned) {
                createSetupYNPTask(universe, filteredNodes)
                    .setSubTaskGroupType(SubTaskGroupType.Provisioning);
                // TODO hack to get the custom params.
                AnsibleSetupServer.Params params = new AnsibleSetupServer.Params();
                if (setupParamsCustomizer != null) {
                  setupParamsCustomizer.accept(params);
                }
                boolean isYbPrebuiltImage =
                    !shouldInstallDbSoftware(
                        universe, params.ignoreUseCustomImageConfig, params.vmUpgradeTaskType);
                createYNPProvisioningTask(
                        universe, filteredNodes, (n, p) -> p.isYbPrebuiltImage = isYbPrebuiltImage)
                    .setSubTaskGroupType(SubTaskGroupType.Provisioning);
                if (universe.getUniverseDetails().fipsEnabled) {
                  // Provisioning has put the node's kernel and crypto policy into FIPS mode, which
                  // only takes effect on reboot. Inside this block so a retry that already moved
                  // the node past Provisioned does not reboot it a second time.
                  createRebootTasks(new ArrayList<>(filteredNodes), false /* isHardReboot */)
                      .setSubTaskGroupType(SubTaskGroupType.Provisioning);
                }
              }
              createInstallNodeAgentTasks(universe, filteredNodes)
                  .setSubTaskGroupType(SubTaskGroupType.Provisioning);
              createWaitForNodeAgentTasks(nodesToBeCreated)
                  .setSubTaskGroupType(SubTaskGroupType.Provisioning);
              if (isLocal) {
                createSetupServerTasks(filteredNodes, setupParamsCustomizer)
                    .setSubTaskGroupType(SubTaskGroupType.Provisioning);
              } else {
                createSetNodeStatusTasks(
                        filteredNodes,
                        NodeStatus.builder().nodeState(NodeState.ServerSetup).build())
                    .setSubTaskGroupType(SubTaskGroupType.Provisioning);
              }
            });

    isNextFallThrough =
        applyOnNodesWithStatus(
            universe,
            nodesToBeCreated,
            isNextFallThrough,
            NodeStatus.builder().nodeState(NodeState.ServerSetup).build(),
            filteredNodes -> {
              createHookProvisionTask(filteredNodes, TriggerType.PostNodeProvision);
              createDbNodePortConnectivityCheckTasksForCreatedNodes(universe, filteredNodes);
              createLocaleCheckTask(filteredNodes)
                  .setSubTaskGroupType(SubTaskGroupType.Provisioning);
              createCheckGlibcTask(
                  filteredNodes,
                  universe.getUniverseDetails().getPrimaryCluster().userIntent.ybSoftwareVersion);
            });

    return isNextFallThrough;
  }

  /**
   * Creates subtasks to configure a set of server nodes. As the tasks are not idempotent, node
   * states are checked to determine if some tasks must be run or skipped. This state checking is
   * ignored if ignoreNodeStatus is true.
   *
   * @param universe universe to which the nodes belong.
   * @param mastersToBeConfigured mastersToBeConfigured, nodes to be configured.
   * @param tServersToBeConfigured tServersToBeConfigured, nodes to be configured.
   * @param ignoreNodeStatus ignore node status if it is set.
   * @param installSoftwareParamsCustomizer callback to customize params.
   * @param gflagsParamsCustomizer callback to customize params.
   * @return true if any of the subtasks are executed or ignoreNodeStatus is true.
   */
  public boolean createConfigureNodeTasks(
      Universe universe,
      Set<NodeDetails> mastersToBeConfigured,
      Set<NodeDetails> tServersToBeConfigured,
      boolean ignoreNodeStatus,
      boolean doValidateGFlags,
      @Nullable Consumer<AnsibleConfigureServers.Params> installSoftwareParamsCustomizer,
      @Nullable Consumer<AnsibleConfigureServers.Params> gflagsParamsCustomizer) {

    Set<NodeDetails> mergedNodes =
        Stream.of(mastersToBeConfigured, tServersToBeConfigured)
            .filter(Objects::nonNull)
            .flatMap(Set::stream)
            .collect(Collectors.toSet());

    // Determine the starting state of the nodes and invoke the callback if
    // ignoreNodeStatus is not set.
    // Install software on all nodes.
    boolean isNextFallThrough =
        applyOnNodesWithStatus(
            universe,
            mergedNodes,
            ignoreNodeStatus,
            NodeStatus.builder().nodeState(NodeState.ServerSetup).build(),
            filteredNodes -> {
              createConfigureServerTasks(filteredNodes, installSoftwareParamsCustomizer)
                  .setSubTaskGroupType(SubTaskGroupType.InstallingSoftware);
            });

    if (doValidateGFlags) {
      String softwareVersion = taskParams().getPrimaryCluster().userIntent.ybSoftwareVersion;
      // Validate GFlags through RPC
      boolean skipRuntimeGflagValidation =
          confGetter.getGlobalConf(GlobalConfKeys.skipRuntimeGflagValidation);
      if (!skipRuntimeGflagValidation) {
        if (Util.compareYBVersions(
                softwareVersion, "2024.2.0.0-b1", "2.27.0.0-b1", true /* suppressFormatError */)
            >= 0) {
          createValidateGFlagsTask(
              null /* newClusters */, true /* useCLIBinary */, softwareVersion);
        }
      }
    }

    // GFlags Task for masters.
    // State remains as SoftwareInstalled, so it is fine to call this one by one for master,
    // TServer.
    if (CollectionUtils.isNotEmpty(mastersToBeConfigured)) {
      isNextFallThrough =
          applyOnNodesWithStatus(
              universe,
              mastersToBeConfigured,
              isNextFallThrough,
              NodeStatus.builder().nodeState(NodeState.SoftwareInstalled).build(),
              filteredNodes -> {
                Cluster primaryCluster = universe.getUniverseDetails().getPrimaryCluster();
                if (primaryCluster != null) {
                  Set<NodeDetails> primaryClusterNodes =
                      getNodesInCluster(primaryCluster.uuid, filteredNodes);
                  if (!primaryClusterNodes.isEmpty()) {
                    // Override master (on primary cluster only) and tserver flags as necessary.
                    // These are idempotent operations.
                    createGFlagsOverrideTasks(
                        primaryClusterNodes, ServerType.MASTER, gflagsParamsCustomizer);
                  }
                }
              });
    }

    // GFlags Task for TServers.
    // State remains as SoftwareInstalled, so it is fine to call this one by one for master,
    // TServer.
    if (CollectionUtils.isNotEmpty(tServersToBeConfigured)) {
      isNextFallThrough =
          applyOnNodesWithStatus(
              universe,
              tServersToBeConfigured,
              isNextFallThrough,
              NodeStatus.builder().nodeState(NodeState.SoftwareInstalled).build(),
              filteredNodes -> {
                createGFlagsOverrideTasks(
                    filteredNodes, ServerType.TSERVER, gflagsParamsCustomizer);
              });
    }

    // All necessary nodes are created. Data move will be done soon.
    isNextFallThrough =
        applyOnNodesWithStatus(
            universe,
            mergedNodes,
            isNextFallThrough,
            NodeStatus.builder().nodeState(NodeState.SoftwareInstalled).build(),
            filteredNodes -> {
              createSetNodeStatusTasks(
                      filteredNodes,
                      NodeStatus.builder().nodeState(NodeState.ToJoinCluster).build())
                  .setSubTaskGroupType(SubTaskGroupType.Provisioning);
            });

    return isNextFallThrough;
  }

  /**
   * Creates subtasks to provision a set of server nodes. As the tasks are not idempotent, node
   * states are checked to determine if some tasks must be run or skipped. This state checking is
   * ignored if ignoreNodeStatus is true.
   *
   * @param universe universe to which the nodes belong.
   * @param nodesToBeCreated nodes to be provisioned.
   * @param ignoreNodeStatus ignore node status if it is set.
   * @param setupServerParamsCustomizer callback to customize params.
   * @param installSoftwareParamsCustomizer callback to customize params.
   * @param gflagsParamsCustomizer callback to customize params.
   * @return true if any of the subtasks are executed or ignoreNodeStatus is true.
   */
  public boolean createProvisionNodeTasks(
      Universe universe,
      Set<NodeDetails> nodesToBeCreated,
      boolean ignoreNodeStatus,
      boolean doValidateGFlags,
      @Nullable Consumer<AnsibleSetupServer.Params> setupServerParamsCustomizer,
      @Nullable Consumer<AnsibleConfigureServers.Params> installSoftwareParamsCustomizer,
      @Nullable Consumer<AnsibleConfigureServers.Params> gflagsParamsCustomizer) {
    boolean isFallThrough =
        createCreateNodeTasks(
            universe, nodesToBeCreated, ignoreNodeStatus, setupServerParamsCustomizer);

    Cluster primaryCluster = universe.getUniverseDetails().getPrimaryCluster();
    Set<NodeDetails> nodesToConfigureMaster =
        nodesToBeCreated.stream()
            .filter(n -> n.isInPlacement(primaryCluster.uuid))
            .collect(Collectors.toSet());

    return createConfigureNodeTasks(
        universe,
        nodesToConfigureMaster,
        nodesToBeCreated,
        isFallThrough,
        doValidateGFlags,
        installSoftwareParamsCustomizer,
        gflagsParamsCustomizer);
  }

  /**
   * Create DB node port connectivity checks after node server setup so that connectivity is
   * validated even when initial prechecks are not applicable (for example, non-onprem providers or
   * first-time universe creation where there are no live nodes yet). For each source node, runs
   * checks to one node in each AZ of its cluster (priority: Live, then ServerSetup,
   * SoftwareInstalled, ToJoinCluster) to verify connectivity across the whole universe.
   */
  private void createDbNodePortConnectivityCheckTasksForCreatedNodes(
      Universe universe, Collection<NodeDetails> sourceNodes) {
    if (CollectionUtils.isEmpty(sourceNodes)) {
      log.debug("Skipping DB node port connectivity check: no source nodes");
      return;
    }
    if (!confGetter.getConfForScope(universe, UniverseConfKeys.enableComprehensivePrechecks)) {
      log.debug("Skipping DB node port connectivity check: comprehensive prechecks are disabled");
      return;
    }

    Map<UUID, List<NodeDetails>> candidateNodesByAz =
        taskParams().nodeDetailsSet.stream()
            .filter(node -> node.azUuid != null)
            .filter(node -> node.placementUuid != null)
            .filter(
                node ->
                    node.state == NodeState.Live
                        || node.state == NodeState.ServerSetup
                        || node.state == NodeState.SoftwareInstalled
                        || node.state == NodeState.ToJoinCluster
                        || node.state == NodeState.ToBeAdded)
            .collect(Collectors.groupingBy(node -> node.azUuid));

    Map<UUID, NodeDetails> liveNodeByAz =
        PlacementInfoUtil.getLiveNodes(taskParams().nodeDetailsSet).stream()
            .filter(node -> node.azUuid != null)
            .collect(
                Collectors.toMap(
                    node -> node.azUuid, Function.identity(), (first, second) -> first));

    doInPrecheckSubTaskGroup(
        "CheckDbNodePortConnectivity",
        subTaskGroup -> {
          for (NodeDetails sourceNode : sourceNodes) {
            if (sourceNode.azUuid == null || sourceNode.placementUuid == null) {
              log.debug(
                  "Skipping DB node port connectivity check for node {}: missing azUuid or"
                      + " placementUuid",
                  sourceNode.nodeName);
              continue;
            }

            // On-prem expands are already covered by precheck tasks against live nodes.
            CloudType providerType = universe.getNodeDeploymentMode(sourceNode);
            if (providerType == CloudType.onprem
                && liveNodeByAz.containsKey(sourceNode.azUuid)
                && !Objects.equals(
                    liveNodeByAz.get(sourceNode.azUuid).nodeName, sourceNode.nodeName)) {
              log.info(
                  "Skipping DB node port connectivity check for node {}: on-prem expand already"
                      + " covered by precheck against live node in AZ",
                  sourceNode.nodeName);
              continue;
            }

            Cluster cluster = taskParams().getClusterByUuid(sourceNode.placementUuid);
            if (cluster == null) {
              log.debug(
                  "Skipping DB node port connectivity check for node {}: cluster not found for"
                      + " placementUuid",
                  sourceNode.nodeName);
              continue;
            }
            PlacementInfo placement = cluster.getOverallPlacement();
            if (placement == null) {
              log.debug(
                  "Skipping DB node port connectivity check for node {}: no placement for cluster",
                  sourceNode.nodeName);
              continue;
            }
            Set<UUID> azUuids = placement.getAllAZUUIDs();
            if (CollectionUtils.isEmpty(azUuids)) {
              log.debug(
                  "Skipping DB node port connectivity check for node {}: no AZs in placement",
                  sourceNode.nodeName);
              continue;
            }

            List<NodeDetails> targetNodes = new ArrayList<>();
            for (UUID azUuid : azUuids) {
              List<NodeDetails> candidatesInAz =
                  candidateNodesByAz.getOrDefault(azUuid, Collections.emptyList()).stream()
                      .filter(node -> sourceNode.placementUuid.equals(node.placementUuid))
                      .filter(node -> !Objects.equals(node.nodeName, sourceNode.nodeName))
                      .collect(Collectors.toList());
              if (candidatesInAz.isEmpty()) {
                continue;
              }
              NodeDetails bestInAz =
                  candidatesInAz.stream()
                      .min(Comparator.comparingInt(n -> getConnectivityCheckPriority(n.state)))
                      .orElse(null);
              if (bestInAz != null) {
                targetNodes.add(bestInAz);
              }
            }

            if (targetNodes.isEmpty()) {
              log.info(
                  "Skipping DB node port connectivity check for node {}: no suitable target node in"
                      + " any AZ",
                  sourceNode.nodeName);
              continue;
            }

            CheckDbNodePortConnectivity.Params params = new CheckDbNodePortConnectivity.Params();
            params.setUniverseUUID(taskParams().getUniverseUUID());
            params.nodeName = sourceNode.nodeName;
            params.nodeUuid = sourceNode.nodeUuid;
            params.azUuid = sourceNode.azUuid;
            params.nodeDetailsSet = taskParams().nodeDetailsSet;
            params.sourceNode = sourceNode;
            params.targetNodes = targetNodes;
            params.userIntentMap =
                getUpdatedUserIntentMap(Iterables.concat(List.of(sourceNode), targetNodes));
            CheckDbNodePortConnectivity task = createTask(CheckDbNodePortConnectivity.class);
            task.initialize(params);
            subTaskGroup.addSubTask(task);
          }
        });
  }

  /**
   * Priority for choosing a target node for connectivity check (lower is better). Prefer Live, then
   * ServerSetup, SoftwareInstalled, ToJoinCluster.
   */
  private static int getConnectivityCheckPriority(NodeDetails.NodeState state) {
    if (state == null) {
      return Integer.MAX_VALUE;
    }
    switch (state) {
      case Live:
        return 0;
      case ServerSetup:
        return 1;
      case SoftwareInstalled:
        return 2;
      case ToJoinCluster:
        return 3;
      case ToBeAdded:
        return 4;
      default:
        return Integer.MAX_VALUE;
    }
  }

  protected void createManageOtelCollectorTasks(
      UniverseDefinitionTaskParams.UserIntent userIntent,
      List<NodeDetails> nodes,
      boolean installOtelCollector,
      TelemetryConfig telemetryConfig,
      Function<NodeDetails, Map<String, String>> nodeToGflags) {
    createManageOtelCollectorTasks(
        userIntent, nodes, installOtelCollector, telemetryConfig, nodeToGflags, false);
  }

  protected void createManageOtelCollectorTasks(
      UniverseDefinitionTaskParams.UserIntent userIntent,
      List<NodeDetails> nodes,
      boolean installOtelCollector,
      TelemetryConfig telemetryConfig,
      Function<NodeDetails, Map<String, String>> nodeToGflags,
      boolean ignoreErrors) {
    // If the node list is empty, we don't need to do anything.
    if (nodes.isEmpty()) {
      return;
    }
    String subGroupDescription =
        String.format(
            "AnsibleConfigureServers (%s) for: %s",
            SubTaskGroupType.ManageOtelCollector, taskParams().nodePrefix);
    TaskExecutor.SubTaskGroup subTaskGroup = createSubTaskGroup(subGroupDescription);
    boolean otelCollectorEnabled =
        installOtelCollector || getUniverse().getUniverseDetails().otelCollectorEnabled;
    for (NodeDetails node : nodes) {
      ManageOtelCollector.Params params = new ManageOtelCollector.Params();
      params.nodeName = node.nodeName;
      params.setUniverseUUID(taskParams().getUniverseUUID());
      params.azUuid = node.azUuid;
      params.installOtelCollector = installOtelCollector;
      params.otelCollectorEnabled = otelCollectorEnabled;
      params.telemetryConfig = telemetryConfig;
      params.deviceInfo = userIntent.evaluateDeviceInfoForNode(node);
      params.gflags = nodeToGflags.apply(node);
      params.ignoreErrors = ignoreErrors;

      ManageOtelCollector task = createTask(ManageOtelCollector.class);
      task.initialize(params);
      task.setUserTaskUUID(getUserTaskUUID());
      subTaskGroup.addSubTask(task);
    }
    subTaskGroup.setSubTaskGroupType(SubTaskGroupType.ManageOtelCollector);
    getRunnableTask().addSubTaskGroup(subTaskGroup);
  }

  /**
   * Queues a collector config rewrite on the nodes for their new master role. It runs last, before
   * the task succeeds, so it cannot delay the role change. A node fails fast if any caller asks.
   */
  protected void queueOtelCollectorConfigRewrite(
      Collection<NodeDetails> nodes, boolean ignoreErrors) {
    for (NodeDetails node : nodes) {
      otelRewriteNodes.putIfAbsent(node.nodeName, node);
      otelRewriteIgnoreErrors.merge(node.nodeName, ignoreErrors, Boolean::logicalAnd);
    }
  }

  @Override
  protected void createFinalSubTasks() {
    super.createFinalSubTasks();
    for (boolean ignoreErrors : new boolean[] {false, true}) {
      createOtelCollectorConfigRewriteTasks(
          otelRewriteNodes.values().stream()
              .filter(n -> otelRewriteIgnoreErrors.get(n.nodeName) == ignoreErrors)
              .collect(Collectors.toList()),
          ignoreErrors);
    }
    otelRewriteNodes.clear();
    otelRewriteIgnoreErrors.clear();
  }

  private void createOtelCollectorConfigRewriteTasks(
      Collection<NodeDetails> nodes, boolean ignoreErrors) {
    if (nodes.isEmpty()) {
      return;
    }
    Universe universe = getUniverse();
    TelemetryConfig telemetryConfig = OtelCollectorUtil.getCurrentTelemetryConfig(universe);
    // The scrape targets follow the node's roles, for the metrics export and the Aeon pipeline.
    if (!universe.getUniverseDetails().otelCollectorEnabled
        || !(OtelCollectorUtil.isMetricsExportEnabledInUniverse(
                telemetryConfig.getMetricsExportConfig())
            || getInstanceOf(AeonMetricsExport.class).isOn(universe))) {
      return;
    }
    Map<UUID, List<NodeDetails>> nodesByCluster =
        nodes.stream().collect(Collectors.groupingBy(n -> n.placementUuid));
    for (Map.Entry<UUID, List<NodeDetails>> entry : nodesByCluster.entrySet()) {
      Cluster cluster = universe.getCluster(entry.getKey());
      // The collector on Kubernetes is a sidecar that helm upgrades configure.
      List<NodeDetails> clusterNodes =
          entry.getValue().stream()
              .filter(n -> cluster.getProviderCloudType(n) != CloudType.kubernetes)
              .collect(Collectors.toList());
      if (clusterNodes.isEmpty()) {
        continue;
      }
      createManageOtelCollectorTasks(
          cluster.userIntent,
          clusterNodes,
          false /* installOtelCollector */,
          telemetryConfig,
          node ->
              GFlagsUtil.getGFlagsForNode(
                  node, ServerType.TSERVER, cluster, universe.getUniverseDetails().clusters),
          ignoreErrors);
    }
  }

  /**
   * Creates subtasks to start master processes on the nodes.
   *
   * @param nodesToBeStarted nodes on which master processes are to be started.
   */
  public void createStartMasterProcessTasks(Collection<NodeDetails> nodesToBeStarted) {
    // No check done for state as the operations are idempotent.
    // Creates the YB cluster by starting the masters in the create mode.
    createStartMasterTasks(nodesToBeStarted)
        .setSubTaskGroupType(SubTaskGroupType.StartingMasterProcess);

    Set<NodeDetails> updatableNodes =
        nodesToBeStarted.stream().filter(n -> !n.isMaster).collect(Collectors.toSet());
    if (updatableNodes.size() > 0) {
      // Mark the node process flags as true.
      createUpdateNodeProcessTasks(updatableNodes, ServerType.MASTER, true /* isAdd */)
          .setSubTaskGroupType(SubTaskGroupType.StartingMasterProcess);
    }

    // Wait for new masters to be responsive.
    createWaitForServersTasks(nodesToBeStarted, ServerType.MASTER)
        .setSubTaskGroupType(SubTaskGroupType.StartingMasterProcess);

    // If there are no universe keys on the universe, it will have no effect.
    if (EncryptionAtRestUtil.getNumUniverseKeys(taskParams().getUniverseUUID()) > 0) {
      createSetActiveUniverseKeysTask().setSubTaskGroupType(SubTaskGroupType.StartingMasterProcess);
    }
  }

  /**
   * Creates subtasks to start tserver processes on the nodes.
   *
   * @param nodesToBeStarted nodes on which tserver processes are to be started.
   */
  public void createStartTserverProcessTasks(
      Collection<NodeDetails> nodesToBeStarted, boolean isYSQLEnabled) {
    createStartTserverProcessTasks(
        nodesToBeStarted, isYSQLEnabled, false /* skipYSQLServerCheck */);
  }

  public void createStartTserverProcessTasks(
      Collection<NodeDetails> nodesToBeStarted,
      boolean isYSQLEnabled,
      boolean skipYSQLServerCheck) {
    // No check done for state as the operations are idempotent.
    // Creates the YB cluster by starting the masters in the create mode.
    createStartTServersTasks(nodesToBeStarted)
        .setSubTaskGroupType(SubTaskGroupType.StartingNodeProcesses);

    Set<NodeDetails> updatableNodes =
        nodesToBeStarted.stream().filter(n -> !n.isTserver).collect(Collectors.toSet());
    // Mark the node process flags as true.
    if (updatableNodes.size() > 0) {
      createUpdateNodeProcessTasks(updatableNodes, ServerType.TSERVER, true /* isAdd */)
          .setSubTaskGroupType(SubTaskGroupType.StartingNodeProcesses);
    }

    // Wait for new tservers to be responsive.
    createWaitForServersTasks(nodesToBeStarted, ServerType.TSERVER)
        .setSubTaskGroupType(SubTaskGroupType.StartingNodeProcesses);

    // [PLAT-5637] Wait for postgres server to be healthy if YSQL is enabled.
    if (isYSQLEnabled && !skipYSQLServerCheck) {
      createWaitForServersTasks(nodesToBeStarted, ServerType.YSQLSERVER)
          .setSubTaskGroupType(SubTaskGroupType.StartingNodeProcesses);
    }
  }

  /**
   * Creates subtasks to start yb-controller processes on the nodes.
   *
   * @param nodesToBeStarted nodes on which yb-controller processes are to be started.
   */
  public void createStartYbcProcessTasks(Set<NodeDetails> nodesToBeStarted) {
    // Create Start yb-controller tasks for non-systemd only
    createStartYbcTasks(nodesToBeStarted).setSubTaskGroupType(SubTaskGroupType.ConfigureUniverse);
    // Wait for yb-controller to be responsive on each node.
    createWaitForYbcServerTask(nodesToBeStarted)
        .setSubTaskGroupType(SubTaskGroupType.ConfigureUniverse);
  }

  /**
   * Updates a master node with master addresses. It can happen before the master process is started
   * or later.
   *
   * @param universe universe to which the nodes belong.
   * @param nodesToBeConfigured nodes to be configured.
   * @param isShellMode configure nodes in shell mode if true.
   * @param ignoreNodeStatus ignore node status if it is set.
   * @param ignoreUseCustomImageConfig ignore using custom image config if it is set.
   * @return true if any of the subtasks are executed or ignoreNodeStatus is true.
   */
  public boolean createConfigureMasterTasks(
      Universe universe,
      Set<NodeDetails> nodesToBeConfigured,
      boolean isShellMode,
      boolean ignoreNodeStatus,
      boolean ignoreUseCustomImageConfig) {
    return applyOnNodesWithStatus(
        universe,
        nodesToBeConfigured,
        false,
        NodeStatus.builder().masterState(MasterState.ToStart).build(),
        nodeDetails -> {
          createConfigureServerTasks(
                  nodeDetails,
                  params -> {
                    params.isMasterInShellMode = isShellMode;
                    params.updateMasterAddrsOnly = true;
                    params.isMaster = true;
                    params.resetMasterState = isShellMode;
                    params.ignoreUseCustomImageConfig = ignoreUseCustomImageConfig;
                    params.masterAddrsOverride =
                        getOrCreateExecutionContext().getMasterAddrsSupplier();
                  })
              .setSubTaskGroupType(SubTaskGroupType.ConfigureUniverse);
        });
  }

  protected int getCGroupSize(NodeDetails nodeDetails) {
    Universe universe = getUniverse();
    Cluster primary = taskParams().getPrimaryCluster();
    if (primary == null) {
      primary = universe.getUniverseDetails().getPrimaryCluster();
    }
    Cluster curCluster = taskParams().getClusterByUuid(nodeDetails.placementUuid);
    if (curCluster == null) {
      curCluster = universe.getUniverseDetails().getClusterByUuid(nodeDetails.placementUuid);
    }
    return getCGroupSize(confGetter, universe, primary, curCluster, nodeDetails);
  }

  public static int getCGroupSize(
      RuntimeConfGetter confGetter,
      Universe universe,
      Cluster primaryCluster,
      Cluster currentCluster,
      NodeDetails nodeDetails) {

    Integer primarySizeFromIntent = primaryCluster.userIntent.getCGroupSize(nodeDetails);
    Integer sizeFromIntent = currentCluster.userIntent.getCGroupSize(nodeDetails);

    if (sizeFromIntent != null || primarySizeFromIntent != null) {
      // Absence of value (or -1) for read replica means to use value from primary cluster.
      if (currentCluster.clusterType == UniverseDefinitionTaskParams.ClusterType.ASYNC
          && (sizeFromIntent == null || sizeFromIntent < 0)) {
        if (primarySizeFromIntent == null) {
          log.error(
              "Incorrect state for cgroup: null for primary but {} for replica", sizeFromIntent);
          return getCGroupSizeFromConfig(confGetter, universe, currentCluster.clusterType);
        }
        return primarySizeFromIntent;
      }
      return sizeFromIntent;
    }
    return getCGroupSizeFromConfig(confGetter, universe, currentCluster.clusterType);
  }

  private static int getCGroupSizeFromConfig(
      RuntimeConfGetter confGetter,
      Universe universe,
      UniverseDefinitionTaskParams.ClusterType clusterType) {
    log.debug("Falling back to runtime config for cgroup size");
    Integer postgresMaxMemMb =
        confGetter.getConfForScope(universe, UniverseConfKeys.dbMemPostgresMaxMemMb);

    // For read replica clusters, use the read replica value if it is >= 0. -1 means to follow
    // what the primary cluster has set.
    Integer rrMaxMemMb =
        confGetter.getConfForScope(universe, UniverseConfKeys.dbMemPostgresReadReplicaMaxMemMb);
    if (clusterType == UniverseDefinitionTaskParams.ClusterType.ASYNC && rrMaxMemMb >= 0) {
      postgresMaxMemMb = rrMaxMemMb;
    }
    return postgresMaxMemMb;
  }

  /**
   * Creates a task to delete a read only cluster info from the universe and adds the task to the
   * task queue.
   *
   * @param clusterUUID uuid of the read-only cluster to be removed.
   */
  public SubTaskGroup createDeleteClusterFromUniverseTask(UUID clusterUUID) {
    SubTaskGroup subTaskGroup = createSubTaskGroup("DeleteClusterFromUniverse");
    DeleteClusterFromUniverse.Params params = new DeleteClusterFromUniverse.Params();
    // Add the universe uuid.
    params.setUniverseUUID(taskParams().getUniverseUUID());
    params.clusterUUID = clusterUUID;
    // Create the task to delete cluster ifo.
    DeleteClusterFromUniverse task = createTask(DeleteClusterFromUniverse.class);
    task.initialize(params);
    // Add it to the task list.
    subTaskGroup.addSubTask(task);
    getRunnableTask().addSubTaskGroup(subTaskGroup);
    return subTaskGroup;
  }

  /**
   * Installs software for the specified type of processes on a set of nodes.
   *
   * @param nodes a collection of nodes to be processed.
   * @param processType type of a processes for the installation - MASTER or TSERVER
   * @param softwareVersion software version to install, if null - takes version from the universe
   *     userIntent
   * @param subTaskGroupType subtask group type for progress display
   */
  public void createSoftwareInstallTasks(
      Collection<NodeDetails> nodes,
      ServerType processType,
      String softwareVersion,
      SubTaskGroupType subTaskGroupType) {

    createSoftwareInstallTasks(
        nodes,
        processType,
        softwareVersion,
        subTaskGroupType,
        null /* ysqlMajorVersionUpgradeState */);
  }

  public void createSoftwareInstallTasks(
      Collection<NodeDetails> nodes,
      ServerType processType,
      String softwareVersion,
      SubTaskGroupType subTaskGroupType,
      YsqlMajorVersionUpgradeState ysqlMajorVersionUpgradeState) {
    // If the node list is empty, we don't need to do anything.
    if (nodes.isEmpty()) {
      return;
    }

    String subGroupDescription =
        String.format(
            "AnsibleConfigureServers (%s) for: %s",
            SubTaskGroupType.InstallingSoftware, taskParams().nodePrefix);
    SubTaskGroup subTaskGroup = createSubTaskGroup(subGroupDescription);
    for (NodeDetails node : nodes) {
      subTaskGroup.addSubTask(
          getAnsibleConfigureServerTask(
              node,
              processType,
              UpgradeTaskSubType.Install,
              softwareVersion,
              taskParams().getYbcSoftwareVersion(),
              ysqlMajorVersionUpgradeState));
    }
    subTaskGroup.setSubTaskGroupType(subTaskGroupType);
    getRunnableTask().addSubTaskGroup(subTaskGroup);
  }

  public void createYbcSoftwareInstallTasks(
      List<NodeDetails> nodes, String softwareVersion, SubTaskGroupType subTaskGroupType) {

    // If the node list is empty, we don't need to do anything.
    if (nodes.isEmpty()) {
      return;
    }

    String subGroupDescription =
        String.format(
            "AnsibleConfigureServers (%s) for: %s",
            SubTaskGroupType.InstallingSoftware, taskParams().nodePrefix);
    SubTaskGroup subTaskGroup = createSubTaskGroup(subGroupDescription);

    // Use stable version for YBC
    String stableYbcVersion = confGetter.getGlobalConf(GlobalConfKeys.ybcStableVersion);
    for (NodeDetails node : nodes) {
      subTaskGroup.addSubTask(
          getAnsibleConfigureServerTask(
              node,
              ServerType.CONTROLLER,
              UpgradeTaskSubType.YbcInstall,
              softwareVersion,
              stableYbcVersion));
    }
    subTaskGroup.setSubTaskGroupType(subTaskGroupType);
    getRunnableTask().addSubTaskGroup(subTaskGroup);
  }

  public void createInstanceExistsCheckTasks(
      UUID universeUuid,
      UniverseDefinitionTaskParams parentTaskParams,
      Collection<NodeDetails> nodes) {
    doInPrecheckSubTaskGroup(
        "InstanceExistsCheck",
        subTaskGroup -> {
          for (NodeDetails node : nodes) {
            if (node.placementUuid == null) {
              String errMsg = String.format("Node %s does not have placement.", node.nodeName);
              throw new RuntimeException(errMsg);
            }
            NodeTaskParams params = new NodeTaskParams();
            params.setUniverseUUID(universeUuid);
            params.nodeName = node.nodeName;
            params.nodeUuid = node.nodeUuid;
            params.azUuid = node.azUuid;
            params.placementUuid = node.placementUuid;
            Cluster parentCluster = parentTaskParams.getClusterByUuid(node.placementUuid);
            params.userIntent =
                parentCluster != null
                    ? parentCluster.userIntent
                    : getUserIntentForExistingNode(Universe.getOrBadRequest(universeUuid), node);
            params.clusters = parentTaskParams.clusters;
            InstanceExistCheck task = createTask(InstanceExistCheck.class);
            task.initialize(params);
            subTaskGroup.addSubTask(task);
          }
        });
  }

  public void createValidateDiskSizeOnNodeRemovalTasks(
      Universe universe, Cluster cluster, Set<NodeDetails> clusterNodes) {
    // TODO cloudEnabled is supposed to be a static config but this is read from runtime config to
    // make itests work.
    boolean cloudEnabled =
        confGetter.getConfForScope(
            Customer.get(universe.getCustomerId()), CustomerConfKeys.cloudEnabled);
    if (cloudEnabled) {
      // This is not enabled for cloud.
      return;
    }
    int targetDiskUsagePercentage =
        confGetter.getConfForScope(universe, UniverseConfKeys.targetNodeDiskUsagePercentage);
    if (targetDiskUsagePercentage <= 0) {
      log.info(
          "Downsize disk size validation is disabled (usageMultiplierPercentage = {})",
          targetDiskUsagePercentage);
      return;
    }

    Set<NodeDetails> tserversToBeRemoved = PlacementInfoUtil.getTserversToBeRemoved(clusterNodes);
    Set<NodeDetails> mastersToBeRemoved = PlacementInfoUtil.getMastersToBeRemoved(clusterNodes);
    if (CollectionUtils.isEmpty(mastersToBeRemoved)
        && CollectionUtils.isEmpty(tserversToBeRemoved)) {
      log.debug("No nodes are getting removed");
    }
    boolean masterChanged = !mastersToBeRemoved.isEmpty();
    boolean tserverChanged = !tserversToBeRemoved.isEmpty();

    UserIntent existingUserIntent = universe.getCluster(cluster.uuid).userIntent;
    for (ServerType serverType : Arrays.asList(ServerType.MASTER, ServerType.TSERVER)) {
      for (NodeDetails nodeDetails : clusterNodes) {
        CloudType cloudType = cluster.getProviderCloudType(nodeDetails);
        if (cloudType == CloudType.onprem) {
          continue;
        }
        DeviceInfo taskDeviceInfo =
            cluster.userIntent.evaluateDeviceInfoForAz(nodeDetails.azUuid, serverType);
        DeviceInfo existingDeviceInfo =
            existingUserIntent.evaluateDeviceInfoForAz(nodeDetails.azUuid, serverType);

        if (taskDeviceInfo != null
            && existingDeviceInfo != null
            && (!Objects.equals(taskDeviceInfo.numVolumes, existingDeviceInfo.numVolumes)
                || !Objects.equals(taskDeviceInfo.volumeSize, existingDeviceInfo.volumeSize))) {
          log.debug("Found change in the {} volume configuration", serverType);

          if (serverType == ServerType.MASTER) {
            masterChanged = true;
          } else {
            tserverChanged = true;
          }
        }
      }
    }
    if (!masterChanged && !tserverChanged) {
      return;
    }
    final boolean masterChangedParam = masterChanged;
    final boolean tserverChangedParam = tserverChanged;
    doInPrecheckSubTaskGroup(
        ValidateNodeDiskSize.class.getSimpleName(),
        subTaskGroup -> {
          ValidateNodeDiskSize.Params params =
              Json.fromJson(Json.toJson(taskParams()), ValidateNodeDiskSize.Params.class);
          params.clusterUuid = cluster.uuid;
          params.nodePrefix = universe.getUniverseDetails().nodePrefix;
          params.mastersChanged = masterChangedParam;
          params.tserversChanged = tserverChangedParam;
          params.targetDiskUsagePercentage = targetDiskUsagePercentage;
          ValidateNodeDiskSize task = createTask(ValidateNodeDiskSize.class);
          task.initialize(params);
          subTaskGroup.addSubTask(task);
        });
  }

  protected AnsibleConfigureServers getAnsibleConfigureServerTask(
      NodeDetails node,
      ServerType processType,
      UpgradeTaskSubType taskSubType,
      String softwareVersion,
      String ybcSoftwareVersion) {
    return getAnsibleConfigureServerTask(
        node,
        processType,
        taskSubType,
        softwareVersion,
        ybcSoftwareVersion,
        null /* ysqlMajorVersionUpgradeState */);
  }

  protected AnsibleConfigureServers getAnsibleConfigureServerTask(
      NodeDetails node,
      ServerType processType,
      UpgradeTaskSubType taskSubType,
      String softwareVersion,
      String ybcSoftwareVersion,
      YsqlMajorVersionUpgradeState ysqlMajorVersionUpgradeState) {
    AnsibleConfigureServers.Params params =
        getAnsibleConfigureServerParams(node, processType, UpgradeTaskType.Software, taskSubType);
    Universe universe = getUniverse();
    UserIntent userIntent =
        universe.getUniverseDetails().getClusterByUuid(node.placementUuid).userIntent;
    // Override ysql major version upgrade state if provided.
    if (ysqlMajorVersionUpgradeState != null) {
      params.ysqlMajorVersionUpgradeState = ysqlMajorVersionUpgradeState;
    }
    if (softwareVersion == null) {
      params.ybSoftwareVersion = userIntent.ybSoftwareVersion;
    } else {
      params.ybSoftwareVersion = softwareVersion;
      if (processType == ServerType.MASTER || processType == ServerType.TSERVER) {
        // GFlags groups may depend on software version, so need to calculate them using fresh one.
        universe
            .getUniverseDetails()
            .clusters
            .forEach(cluster -> cluster.userIntent.ybSoftwareVersion = softwareVersion);
        params.gflags =
            GFlagsUtil.getGFlagsForNode(
                node,
                processType,
                universe.getCluster(node.placementUuid),
                universe.getUniverseDetails().clusters);
      }
    }
    params.setYbcSoftwareVersion(ybcSoftwareVersion);
    if (!StringUtils.isEmpty(params.getYbcSoftwareVersion())) {
      params.setEnableYbc(true);
    }

    AnsibleConfigureServers task = createTask(AnsibleConfigureServers.class);
    task.initialize(params);
    task.setUserTaskUUID(getUserTaskUUID());
    return task;
  }

  protected AnsibleConfigureServers getAnsibleConfigureServerTask(
      NodeDetails node,
      ServerType processType,
      UpgradeTaskSubType taskSubType,
      String softwareVersion) {
    return getAnsibleConfigureServerTask(
        node,
        processType,
        taskSubType,
        softwareVersion,
        confGetter.getGlobalConf(GlobalConfKeys.ybcStableVersion));
  }

  public AnsibleConfigureServers.Params getAnsibleConfigureServerParams(
      NodeDetails node,
      ServerType processType,
      UpgradeTaskType type,
      UpgradeTaskSubType taskSubType) {
    return getAnsibleConfigureServerParams(
        getUniverse().getUniverseDetails().getClusterByUuid(node.placementUuid).userIntent,
        node,
        processType,
        type,
        taskSubType);
  }

  public AnsibleConfigureServers.Params getAnsibleConfigureServerParams(
      UserIntent userIntent,
      NodeDetails node,
      ServerType processType,
      UpgradeTaskType type,
      UpgradeTaskSubType taskSubType) {
    AnsibleConfigureServers.Params params =
        getBaseAnsibleServerTaskParams(userIntent, node, processType, type, taskSubType);
    Universe universe = getUniverse();
    Map<String, String> gflags =
        GFlagsUtil.getGFlagsForNode(
            node,
            processType,
            universe.getCluster(node.placementUuid),
            universe.getUniverseDetails().clusters);
    // Add the universe uuid.
    params.setUniverseUUID(taskParams().getUniverseUUID());

    params.setEnableYbc(taskParams().isEnableYbc());
    params.setYbcSoftwareVersion(confGetter.getGlobalConf(GlobalConfKeys.ybcStableVersion));
    params.installYbc = taskParams().installYbc;
    params.setYbcInstalled(taskParams().isYbcInstalled());
    params.ybcGflags = userIntent.ybcFlags;
    params.isMaster = node.isMaster;

    params.rootAndClientRootCASame = taskParams().rootAndClientRootCASame;

    params.allowInsecure = taskParams().allowInsecure;
    params.setTxnTableWaitCountFlag = taskParams().setTxnTableWaitCountFlag;

    UUID custUUID = Customer.get(universe.getCustomerId()).getUuid();
    params.callhomeLevel = CustomerConfig.getCallhomeLevel(custUUID);
    params.rootCA = universe.getUniverseDetails().rootCA;
    params.setClientRootCA(universe.getUniverseDetails().getClientRootCA());
    params.rootAndClientRootCASame = universe.getUniverseDetails().rootAndClientRootCASame;

    // Add testing flag.
    params.itestS3PackagePath = taskParams().itestS3PackagePath;
    params.gflags = gflags;
    params.cgroupSize = getCGroupSize(node);
    return params;
  }

  protected SubTaskGroup createUpdateUniverseIntentTask(Cluster cluster) {
    return createUpdateUniverseIntentTask(cluster, false /*updatePlacementInfo*/);
  }

  protected SubTaskGroup createUpdateUniverseIntentTask(
      Cluster cluster, boolean updatePlacementInfo) {
    if (cluster == null) {
      // can be null if only editing read replica
      return null;
    }
    SubTaskGroup subTaskGroup = createSubTaskGroup("UniverseUpdateDetails");
    UpdateUniverseIntent.Params params = new UpdateUniverseIntent.Params();
    params.setUniverseUUID(taskParams().getUniverseUUID());
    params.updatePlacementInfo = updatePlacementInfo;
    params.clusters = Collections.singletonList(cluster);
    params.clusterNodeDetails =
        taskParams().getNodesInCluster(cluster.uuid).stream()
            .filter(n -> n.state != NodeState.ToBeRemoved)
            .collect(Collectors.toList());
    UpdateUniverseIntent task = createTask(UpdateUniverseIntent.class);
    task.initialize(params);
    task.setUserTaskUUID(getUserTaskUUID());
    subTaskGroup.addSubTask(task);
    getRunnableTask().addSubTaskGroup(subTaskGroup);
    return subTaskGroup;
  }

  /** Creates a task to update DB Api in universe details. */
  protected SubTaskGroup createUpdateDBApiDetailsTask(
      boolean enableYSQL, boolean enableYSQLAuth, boolean enableYCQL, boolean enableYCQLAuth) {
    SubTaskGroup subTaskGroup = createSubTaskGroup("UpdateClusterAPIDetails");
    UpdateClusterAPIDetails.Params params = new UpdateClusterAPIDetails.Params();
    params.setUniverseUUID(taskParams().getUniverseUUID());
    params.enableYCQL = enableYCQL;
    params.enableYCQLAuth = enableYCQLAuth;
    params.enableYSQL = enableYSQL;
    params.enableYSQLAuth = enableYSQLAuth;
    UpdateClusterAPIDetails task = createTask(UpdateClusterAPIDetails.class);
    task.initialize(params);
    subTaskGroup.addSubTask(task);
    getRunnableTask().addSubTaskGroup(subTaskGroup);
    return subTaskGroup;
  }

  protected SubTaskGroup createUpdateDBApiDetailsTask(
      boolean enableYSQL,
      boolean enableYSQLAuth,
      boolean enableConnectionPooling,
      boolean enableYCQL,
      boolean enableYCQLAuth) {
    return createUpdateDBApiDetailsTask(
        enableYSQL,
        enableYSQLAuth,
        enableConnectionPooling,
        new HashMap<>(),
        enableYCQL,
        enableYCQLAuth);
  }

  protected SubTaskGroup createUpdateDBApiDetailsTask(
      boolean enableYSQL,
      boolean enableYSQLAuth,
      boolean enableConnectionPooling,
      Map<UUID, SpecificGFlags> connectionPoolingGflags,
      boolean enableYCQL,
      boolean enableYCQLAuth) {
    SubTaskGroup subTaskGroup = createSubTaskGroup("UpdateClusterAPIDetails");
    UpdateClusterAPIDetails.Params params = new UpdateClusterAPIDetails.Params();
    params.setUniverseUUID(taskParams().getUniverseUUID());
    params.enableYCQL = enableYCQL;
    params.enableYCQLAuth = enableYCQLAuth;
    params.enableConnectionPooling = enableConnectionPooling;
    params.connectionPoolingGflags = connectionPoolingGflags;
    params.enableYSQL = enableYSQL;
    params.enableYSQLAuth = enableYSQLAuth;
    UpdateClusterAPIDetails task = createTask(UpdateClusterAPIDetails.class);
    task.initialize(params);
    subTaskGroup.addSubTask(task);
    getRunnableTask().addSubTaskGroup(subTaskGroup);
    return subTaskGroup;
  }

  /** Creates a task to update DB communication ports in universe details. */
  protected SubTaskGroup createUpdateUniverseCommunicationPortsTask(CommunicationPorts ports) {
    SubTaskGroup subTaskGroup = createSubTaskGroup("UpdateUniverseCommunicationPorts");
    UpdateUniverseCommunicationPorts.Params params = new UpdateUniverseCommunicationPorts.Params();
    params.setUniverseUUID(taskParams().getUniverseUUID());
    params.communicationPorts = ports;
    UpdateUniverseCommunicationPorts task = createTask(UpdateUniverseCommunicationPorts.class);
    task.initialize(params);
    subTaskGroup.addSubTask(task);
    getRunnableTask().addSubTaskGroup(subTaskGroup);
    return subTaskGroup;
  }

  protected void createNodePrecheckTasks(
      NodeDetails node,
      Set<ServerType> processTypes,
      SubTaskGroupType subGroupType,
      boolean skipCheckNodesAreSafeToTakeDown,
      @Nullable String targetSoftwareVersion) {
    boolean underReplicatedTabletsCheckEnabled =
        confGetter.getConfForScope(
            getUniverse(), UniverseConfKeys.underReplicatedTabletsCheckEnabled);
    if (underReplicatedTabletsCheckEnabled && processTypes.contains(ServerType.TSERVER)) {
      SubTaskGroup subTaskGroup =
          createCheckUnderReplicatedTabletsTask(node, targetSoftwareVersion);
      if (!taskParams().isRunOnlyPrechecks()) {
        subTaskGroup.setSubTaskGroupType(subGroupType);
      }
    }
    if (!skipCheckNodesAreSafeToTakeDown) {
      createCheckNodesAreSafeToTakeDownTask(
          Collections.singletonList(UpgradeTaskBase.MastersAndTservers.from(node, processTypes)),
          targetSoftwareVersion,
          false);
    }
  }

  /**
   * Checks whether cluster contains any under replicated tablets before proceeding.
   *
   * @param node node to check for under replicated tablets
   * @param targetSoftwareVersion software version to check if under replicated tablets endpoint is
   *     enabled. If null, will use the current software version of the node in the universe
   * @return the created task group.
   */
  protected SubTaskGroup createCheckUnderReplicatedTabletsTask(
      NodeDetails node, @Nullable String targetSoftwareVersion) {
    Function<Duration, ITask> taskFunc =
        maxWaitTime -> {
          CheckUnderReplicatedTablets.Params params = new CheckUnderReplicatedTablets.Params();
          params.targetSoftwareVersion = targetSoftwareVersion;
          params.setUniverseUUID(taskParams().getUniverseUUID());
          params.maxWaitTime = maxWaitTime;
          params.nodeName = node.nodeName;
          CheckUnderReplicatedTablets task = createTask(CheckUnderReplicatedTablets.class);
          task.initialize(params);
          return task;
        };
    if (taskParams().isRunOnlyPrechecks()) {
      return doInPrecheckSubTaskGroup(
          "CheckUnderReplicatedTables",
          subTaskGroup -> subTaskGroup.addSubTask(taskFunc.apply(Duration.ofMillis(1))));
    }
    Duration maxWaitTime =
        confGetter.getConfForScope(getUniverse(), UniverseConfKeys.underReplicatedTabletsTimeout);
    SubTaskGroup subTaskGroup =
        createSubTaskGroup("CheckUnderReplicatedTables", SubTaskGroupType.PreflightChecks);
    subTaskGroup.addSubTask(taskFunc.apply(maxWaitTime));
    getRunnableTask().addSubTaskGroup(subTaskGroup);
    return subTaskGroup;
  }

  /** Creates a task to reset api password from custom to default password. */
  protected void createResetAPIPasswordTask(
      ConfigureDBApiParams params, SubTaskGroupType subTaskGroupType) {
    if (!params.enableYCQLAuth && !StringUtils.isEmpty(params.ycqlPassword)) {
      createChangeAdminPasswordTask(
              null /* primaryCluster */,
              null /* ysqlPassword */,
              null /* ysqlCurrentPassword */,
              null /* ysqlUserName */,
              null /* ysqlDbName */,
              Util.DEFAULT_YCQL_PASSWORD,
              params.ycqlPassword,
              Util.DEFAULT_YCQL_USERNAME,
              true /* validateCurrentPassword */)
          .setSubTaskGroupType(subTaskGroupType);
    }
    if (!params.enableYSQLAuth && !StringUtils.isEmpty(params.ysqlPassword)) {
      createChangeAdminPasswordTask(
              null /* primaryCluster */,
              Util.DEFAULT_YSQL_PASSWORD,
              params.ysqlPassword,
              Util.DEFAULT_YSQL_USERNAME,
              Util.YUGABYTE_DB,
              null /* ycqlPassword */,
              null /* ycqlCurrentPassword */,
              null /* ycqlUserName */,
              true /* validateCurrentPassword */)
          .setSubTaskGroupType(subTaskGroupType);
    }
  }

  /** Creates a task to update API password from default to custom password. */
  protected void createUpdateAPIPasswordTask(
      ConfigureDBApiParams params, SubTaskGroupType subTaskGroupType) {
    if (params.enableYCQLAuth && !StringUtils.isEmpty(params.ycqlPassword)) {
      createChangeAdminPasswordTask(
              null /* primaryCluster */,
              null /* ysqlPassword */,
              null /* ysqlCurrentPassword */,
              null /* ysqlUserName */,
              null /* ysqlDbName */,
              params.ycqlPassword,
              Util.DEFAULT_YCQL_PASSWORD,
              Util.DEFAULT_YCQL_USERNAME)
          .setSubTaskGroupType(subTaskGroupType);
    }
    if (params.enableYSQLAuth && !StringUtils.isEmpty(params.ysqlPassword)) {
      createChangeAdminPasswordTask(
              null /* primaryCluster */,
              params.ysqlPassword,
              Util.DEFAULT_YSQL_PASSWORD,
              Util.DEFAULT_YSQL_USERNAME,
              Util.YUGABYTE_DB,
              null /* ycqlPassword */,
              null /* ycqlCurrentPassword */,
              null /* ycqlUserName */)
          .setSubTaskGroupType(subTaskGroupType);
    }
  }

  /**
   * Add basic precheck tasks: 1) Check that cluster composition matches the expected one 2) Check
   * that there are no leaderless tablets
   */
  protected void addBasicPrecheckTasks() {
    if (isFirstTry()) {
      checkLeaderlessTablets();
      verifyClustersConsistency();
    }
  }

  /**
   * Verify that current cluster composition matches the expected one. (Check that we don't have
   * unexpected masters or tservers)
   */
  protected void verifyClustersConsistency() {
    verifyClustersConsistency(null);
  }

  /**
   * Verify that current cluster composition matches the expected one. (Check that we don't have
   * unexpected masters or tservers)
   *
   * @param skipMaybeRunning - list of node names, which could have processes running despite yba
   *     state
   */
  protected void verifyClustersConsistency(Set<String> skipMaybeRunning) {
    if (confGetter.getConfForScope(getUniverse(), UniverseConfKeys.verifyClusterStateBeforeTask)) {
      doInPrecheckSubTaskGroup(
          "CheckClusterConsistency",
          subTaskGroup -> {
            CheckClusterConsistency.Params params = new CheckClusterConsistency.Params();
            params.setUniverseUUID(taskParams().getUniverseUUID());
            params.skipMayBeRunning = skipMaybeRunning;
            params.runOnlyPrechecks = taskParams().isRunOnlyPrechecks();
            CheckClusterConsistency task = createTask(CheckClusterConsistency.class);
            task.initialize(params);
            // Add it to the task list.
            subTaskGroup.addSubTask(task);
          });
    }
  }

  protected void checkLeaderlessTablets() {
    if (confGetter.getConfForScope(getUniverse(), UniverseConfKeys.leaderlessTabletsCheckEnabled)) {
      doInPrecheckSubTaskGroup(
          "CheckLeaderlessTablets",
          subTaskGroup -> {
            ServerSubTaskParams params = new ServerSubTaskParams();
            params.setUniverseUUID(taskParams().getUniverseUUID());
            params.runOnlyPrechecks = taskParams().isRunOnlyPrechecks();

            CheckLeaderlessTablets checkLeaderlessTablets =
                createTask(CheckLeaderlessTablets.class);
            checkLeaderlessTablets.initialize(params);
            subTaskGroup.addSubTask(checkLeaderlessTablets);
          });
    }
  }

  protected void createCheckNodesAreSafeToTakeDownTask(
      List<UpgradeTaskBase.MastersAndTservers> mastersAndTservers,
      String targetSoftwareVersion,
      boolean fallbackToSingleSplits) {
    if (CollectionUtils.isEmpty(mastersAndTservers)) {
      return;
    }
    if (confGetter.getConfForScope(getUniverse(), UniverseConfKeys.useNodesAreSafeToTakeDown)) {
      doInPrecheckSubTaskGroup(
          "CheckNodesAreSafeToTakeDown",
          subTaskGroup -> {
            CheckNodesAreSafeToTakeDown.Params params = new CheckNodesAreSafeToTakeDown.Params();
            params.setUniverseUUID(taskParams().getUniverseUUID());
            params.targetSoftwareVersion = targetSoftwareVersion;
            params.nodesToCheck = mastersAndTservers;
            params.fallbackToSingleSplits = fallbackToSingleSplits;
            params.runOnlyPrechecks = taskParams().isRunOnlyPrechecks();

            CheckNodesAreSafeToTakeDown checkNodesAreSafeToTakeDown =
                createTask(CheckNodesAreSafeToTakeDown.class);
            checkNodesAreSafeToTakeDown.initialize(params);
            subTaskGroup.addSubTask(checkNodesAreSafeToTakeDown);
          });
    }
  }

  protected SubTaskGroup createSleepAfterStartupTask(
      UUID universeUUID, Collection<ServerType> processTypes, String dateKey) {
    int sleepTime =
        processTypes.stream()
            .filter(p -> p != ServerType.CONTROLLER)
            .mapToInt(this::getSleepTimeForProcess)
            .max()
            .orElse(-1);
    return createSleepAfterStartupTask(universeUUID, processTypes, dateKey, sleepTime);
  }

  protected SubTaskGroup createSleepAfterStartupTask(
      UUID universeUUID, Collection<ServerType> processTypes, String dateKey, long sleepTime) {
    if (sleepTime <= 0) {
      log.debug("Skipping wait for processes {}", processTypes);
      return null;
    }
    SubTaskGroup subTaskGroup = createSubTaskGroup("WaitUntilTime");
    WaitStartingFromTime.Params params = new WaitStartingFromTime.Params();
    params.setUniverseUUID(universeUUID);
    params.sleepTime = sleepTime;
    params.dateKey = dateKey;

    WaitStartingFromTime task = createTask(WaitStartingFromTime.class);
    task.initialize(params);
    subTaskGroup.addSubTask(task);
    getRunnableTask().addSubTaskGroup(subTaskGroup);
    return subTaskGroup;
  }

  /**
   * Runs pgrep command on the remote DB nodes to find the process states match the expected state.
   *
   * @param universe the universe to which the nodes belong.
   * @param nodes the nodes.
   * @param serverType server type to be checked.
   * @param ensureRunning true if running state is expected else false.
   * @param failedNodeCallback callback to accept the failed nodes. If it null, exception is thrown
   *     else the callback is invoked.
   * @return the subtask group.
   */
  protected SubTaskGroup createCheckProcessStateTask(
      Universe universe,
      Collection<NodeDetails> nodes,
      ServerType serverType,
      boolean ensureRunning,
      @Nullable Consumer<NodeDetails> failedNodeCallback) {
    String processName;
    if (serverType == ServerType.MASTER) {
      processName = "yb-master";
    } else if (serverType == ServerType.TSERVER) {
      processName = "yb-tserver";
    } else if (serverType == ServerType.CONTROLLER) {
      processName = "yb-controller";
    } else {
      throw new IllegalArgumentException("Unknown server type " + serverType);
    }
    // Command is run in shell. Make it return 0 even if pgrep returns non-zero on pattern mismatch.
    List<String> command = Util.getCheckProcessStatusCommand("yugabyte", processName);
    log.debug("Creating task to run command {}", command);
    BiConsumer<NodeDetails, ShellResponse> consumer =
        (node, response) -> {
          String message = response.processErrors().getMessage();
          log.debug("Output of command {} for node {}: {}", command, node.nodeName, message);
          boolean isProcessRunningOrEnabled =
              StringUtils.isNotBlank(message)
                  && (message.contains(processName) || message.contains("enabled"));
          if (isProcessRunningOrEnabled != ensureRunning) {
            if (failedNodeCallback != null) {
              failedNodeCallback.accept(node);
            } else {
              String errMsg =
                  String.format(
                      "Process %s must be %s on node %s but it is not",
                      processName,
                      ensureRunning ? "running/enabled" : "stopped/disabled",
                      node.nodeName);
              throw new RuntimeException(errMsg);
            }
          }
        };
    return createRunNodeCommandTask(universe, nodes, command, consumer, null /* shell context */);
  }

  /**
   * Run 'loginctl enable-linger yugabyte' to see if the command can be run.
   *
   * @param universe the universe to which the nodes belong.
   * @param nodes the nodes.
   * @param shellContext the shell context to be used.
   * @return the subtask group.
   */
  protected SubTaskGroup createRunEnableLingerTask(
      Universe universe,
      Collection<NodeDetails> nodes,
      @Nullable ShellProcessContext shellContext) {
    // Command is run in shell.
    List<String> command =
        ImmutableList.<String>builder()
            .add("loginctl")
            .add("enable-linger")
            .add("yugabyte")
            .add(">/dev/null")
            .add("2>&1")
            .build();
    // Check only the exit code in shellProcessHandler.
    return createRunNodeCommandTask(
        universe,
        nodes,
        command,
        (n, r) -> r.processErrors("linger could not be enabled for yugabyte user"),
        shellContext);
  }

  protected <X> SubTaskGroup addParallelTasks(
      Collection<X> vals,
      Function<X, ITask> taskInitializer,
      String subTaskGroupName,
      UserTaskDetails.SubTaskGroupType subTaskGroupType) {
    return addParallelTasks(vals, taskInitializer, subTaskGroupName, subTaskGroupType, false);
  }

  protected <X> SubTaskGroup addParallelTasks(
      Collection<X> vals,
      Function<X, ITask> taskInitializer,
      String subTaskGroupName,
      UserTaskDetails.SubTaskGroupType subTaskGroupType,
      boolean ignoreErrors) {
    SubTaskGroup subTaskGroup =
        createSubTaskGroup(subTaskGroupName, subTaskGroupType, ignoreErrors);
    vals.forEach(
        value -> {
          subTaskGroup.addSubTask(taskInitializer.apply(value));
        });
    getRunnableTask().addSubTaskGroup(subTaskGroup);
    subTaskGroup.setSubTaskGroupType(subTaskGroupType);
    return subTaskGroup;
  }

  protected RollMaxBatchSize getCurrentRollBatchSize(
      Universe universe, RollMaxBatchSize rollMaxBatchSizeFromParams) {
    RollMaxBatchSize rollMaxBatchSize = new RollMaxBatchSize();
    if (!isBatchRollEnabled(universe, confGetter)) {
      return rollMaxBatchSize;
    }
    if (rollMaxBatchSizeFromParams != null) {
      rollMaxBatchSize = rollMaxBatchSizeFromParams;
    } else {
      RollMaxBatchSize max = UpgradeTaskBase.getMaxNodesToRoll(universe);
      int percent =
          confGetter.getConfForScope(universe, UniverseConfKeys.upgradeBatchRollAutoPercent);
      int number =
          confGetter.getConfForScope(universe, UniverseConfKeys.upgradeBatchRollAutoNumber);
      int numberToSet = 0;
      if (percent > 0) {
        numberToSet = max.getPrimaryBatchSize() * percent / 100;
      } else if (number > 1) {
        numberToSet = Math.min(number, max.getPrimaryBatchSize());
      }
      if (numberToSet > 1) {
        rollMaxBatchSize.setPrimaryBatchSize(numberToSet);
        rollMaxBatchSize.setReadReplicaBatchSize(numberToSet);
      }
    }
    if (getTaskCache() != null && getTaskCache().get(SPLIT_FALLBACK) != null) {
      RollMaxBatchSize fallback = getTaskCache().get(SPLIT_FALLBACK, RollMaxBatchSize.class);
      // Setting this only for primary cluster, RR still can be rolled with any speed.
      rollMaxBatchSize.setPrimaryBatchSize(fallback.getPrimaryBatchSize());
    }
    return rollMaxBatchSize;
  }

  public void createResumeUniverseTasks(
      Universe universe,
      UUID customerUUID,
      boolean updateCerts,
      Consumer<Universe> afterUpdateCerts) {
    UniverseDefinitionTaskParams universeDetails = universe.getUniverseDetails();
    Collection<NodeDetails> nodes = universe.getNodes();

    if (!universeDetails.isImportedUniverse()) {
      // Create tasks to resume the existing nodes.
      createResumeServerTasks(universe).setSubTaskGroupType(SubTaskGroupType.ResumeUniverse);
    }

    List<NodeDetails> tserverNodeList = universe.getTServers();
    List<NodeDetails> masterNodeList = universe.getMasters();

    Set<NodeDetails> azureNodes =
        Util.filterByProviderType(nodes, universeDetails.clusters, CloudType.azu);
    if (!azureNodes.isEmpty()) {
      createServerInfoTasks(azureNodes).setSubTaskGroupType(SubTaskGroupType.Provisioning);
    }

    if (universeDetails.installNodeAgent || universeDetails.nodeAgentMissing) {
      createInstallNodeAgentTasks(universe, nodes, true /* force install */)
          .setSubTaskGroupType(SubTaskGroupType.ResumeUniverse);
    }
    createWaitForNodeAgentTasks(nodes).setSubTaskGroupType(SubTaskGroupType.ResumeUniverse);
    // Optimistically rotate node-to-node server certificates before starting DB processes
    // Also see CertsRotate
    if (universeDetails.rootCA != null) {
      CertificateInfo rootCert = CertificateInfo.get(universeDetails.rootCA);

      if (rootCert == null) {
        log.error("Root certificate not found for {}", universe.getUniverseUUID());
      } else if (updateCerts && rootCert.getCertType() == CertConfigType.SelfSigned) {
        SubTaskGroupType certRotate = RotatingCert;
        taskParams().rootCA = universeDetails.rootCA;
        taskParams().setClientRootCA(universeDetails.getClientRootCA());
        createCertUpdateTasks(
            masterNodeList,
            tserverNodeList,
            certRotate,
            CertsRotateParams.CertRotationType.ServerCert,
            CertsRotateParams.CertRotationType.None);
        // After the group is run, invoke the callback to register checkpoint upto this because once
        // the processes start running, the certs cannot be updated.
        createUniverseSetTlsParamsTask(certRotate)
            .setAfterGroupRunListener(g -> afterUpdateCerts.accept(universe));
      }
    }

    // Make sure clock skew is low enough on the master nodes.
    createWaitForClockSyncTasks(universe, masterNodeList)
        .setSubTaskGroupType(SubTaskGroupType.StartingMasterProcess);

    createStartMasterProcessTasks(masterNodeList);
    for (NodeDetails nodeDetails : masterNodeList) {
      createWaitForServerReady(nodeDetails, ServerType.MASTER)
          .setSubTaskGroupType(SubTaskGroupType.StartingNodeProcesses);
    }

    // Make sure clock skew is low enough on the tserver nodes.
    createWaitForClockSyncTasks(universe, tserverNodeList)
        .setSubTaskGroupType(SubTaskGroupType.StartingNodeProcesses);

    createStartTServerTasks(tserverNodeList)
        .setSubTaskGroupType(SubTaskGroupType.StartingNodeProcesses);
    createWaitForServersTasks(tserverNodeList, ServerType.TSERVER)
        .setSubTaskGroupType(SubTaskGroupType.StartingNodeProcesses);
    for (NodeDetails nodeDetails : tserverNodeList) {
      createWaitForServerReady(nodeDetails, ServerType.TSERVER)
          .setSubTaskGroupType(SubTaskGroupType.StartingNodeProcesses);
    }

    if (universe.isYbcEnabled()) {
      List<NodeDetails> nodesList =
          Sets.union(new HashSet<>(tserverNodeList), new HashSet<>(masterNodeList)).stream()
              .collect(Collectors.toList());
      createStartYbcTasks(nodesList).setSubTaskGroupType(SubTaskGroupType.StartingNodeProcesses);

      // Wait for yb-controller to be responsive on each node.
      createWaitForYbcServerTask(new HashSet<>(nodesList))
          .setSubTaskGroupType(SubTaskGroupType.ConfigureUniverse);
    }

    // Set the node state to live.
    Set<NodeDetails> nodesToMarkLive =
        nodes.stream().filter(node -> node.isMaster || node.isTserver).collect(Collectors.toSet());
    createSetNodeStateTasks(nodesToMarkLive, NodeDetails.NodeState.Live)
        .setSubTaskGroupType(SubTaskGroupType.ConfigureUniverse);

    // Create alert definition files.
    createUnivManageAlertDefinitionsTask(true).setSubTaskGroupType(SubTaskGroupType.ResumeUniverse);

    createSwamperTargetUpdateTask(false);
    // Mark universe task state to success.

    createMarkSourceMetricsTask(universe, MetricSourceState.ACTIVE)
        .setSubTaskGroupType(SubTaskGroupType.ResumeUniverse);

    createUpdateUniverseFieldsTask(
        u -> {
          UniverseDefinitionTaskParams details = u.getUniverseDetails();
          details.universePaused = false;
          u.setUniverseDetails(details);
        });
  }

  /**
   * Resolves the target software version for finalize/YSQL upgrade tasks. Prefers {@code
   * prevYBSoftwareConfig.targetUpgradeSoftwareVersion} when set (in-flight upgrade before {@code
   * userIntent.ybSoftwareVersion} is updated); otherwise falls back to {@code userIntent}.
   */
  protected static String resolveTargetSoftwareVersion(Universe universe) {
    UniverseDefinitionTaskParams.PrevYBSoftwareConfig prev =
        universe.getUniverseDetails().prevYBSoftwareConfig;
    if (prev != null && !StringUtils.isEmpty(prev.getTargetUpgradeSoftwareVersion())) {
      return prev.getTargetUpgradeSoftwareVersion();
    }
    return universe.getUniverseDetails().getPrimaryCluster().userIntent.ybSoftwareVersion;
  }

  /**
   * Records {@code targetVersion} as the software version when the user intent still holds an older
   * one. Finalize clears prevYBSoftwareConfig, the only other record of the target.
   */
  protected void createUpdateSoftwareVersionTaskIfStale(
      Universe universe, String targetVersion, SubTaskGroupType subTaskGroupType) {
    if (!targetVersion.equals(
        universe.getUniverseDetails().getPrimaryCluster().userIntent.ybSoftwareVersion)) {
      createUpdateSoftwareVersionTask(targetVersion, false /* isSoftwareUpdateViaVm */)
          .setSubTaskGroupType(subTaskGroupType);
    }
  }

  protected void createFinalizeUpgradeTasks(
      boolean upgradeSystemCatalog,
      boolean finalizeCatalogUpgrade,
      boolean requireAdditionalSuperUserForCatalogUpgrade) {
    createFinalizeUpgradeTasks(
        upgradeSystemCatalog,
        finalizeCatalogUpgrade,
        requireAdditionalSuperUserForCatalogUpgrade,
        true /* saveReadyState */,
        false /* ignorePromoteAutoFlagsErrors */);
  }

  /**
   * Finalize subtasks, ending with the Ready state unless {@code saveReadyState} is false; a caller
   * that passes false must save Ready (rollback disallowed) itself, together with the version.
   *
   * <p>{@code ignorePromoteAutoFlagsErrors} must be true when finalizing inside an upgrade task. A
   * failure there leaves the universe in UpgradeFailed after rollback was disallowed (and the YSQL
   * major catalog possibly finalized), and retrying the upgrade re-allows rollback.
   */
  protected void createFinalizeUpgradeTasks(
      boolean upgradeSystemCatalog,
      boolean finalizeCatalogUpgrade,
      boolean requireAdditionalSuperUserForCatalogUpgrade,
      boolean saveReadyState,
      boolean ignorePromoteAutoFlagsErrors) {
    Universe universe = getUniverse();

    createClearSoftwareUpgradeProgressTask();

    createUpdateUniverseSoftwareUpgradeStateTask(
        UniverseDefinitionTaskParams.SoftwareUpgradeState.Finalizing,
        false /* isSoftwareRollbackAllowed */,
        true /* retainPrevYBSoftwareConfig */);

    if (!confGetter.getConfForScope(universe, UniverseConfKeys.skipUpgradeFinalize)) {
      if (finalizeCatalogUpgrade) {
        createFinalizeYsqlMajorCatalogUpgradeTask();
      }
      // Promote all auto flags upto class External.
      createPromoteAutoFlagTask(
          universe.getUniverseUUID(),
          ignorePromoteAutoFlagsErrors /* ignoreErrors */,
          AutoFlagUtil.EXTERNAL_AUTO_FLAG_CLASS_NAME /* maxClass */);

      if (upgradeSystemCatalog) {
        // Run YSQL upgrade on the universe.
        createRunYsqlUpgradeTask(resolveTargetSoftwareVersion(universe));
      }

      if (requireAdditionalSuperUserForCatalogUpgrade) {
        // Delete the superuser created for catalog upgrade.
        createManageCatalogUpgradeSuperUserTask(Action.DELETE_USER);
      }
    } else {
      log.info("Skipping upgrade finalization for universe : " + universe.getUniverseUUID());
    }

    // Re-enable PITR configs after successful upgrade finalization
    // This also updates intermittentMinRecoverTimeInMillis for all PITR configs
    createEnablePitrConfigTask();

    if (saveReadyState) {
      createUpdateUniverseSoftwareUpgradeStateTask(
          UniverseDefinitionTaskParams.SoftwareUpgradeState.Ready,
          false /* isSoftwareRollbackAllowed */);
    }
  }

  protected void createEnablePitrConfigTask() {
    SubTaskGroup subTaskGroup =
        createSubTaskGroup("EnablePitrConfig", SubTaskGroupType.ConfigureUniverse);
    EnablePitrConfig.Params params = new EnablePitrConfig.Params();
    params.setUniverseUUID(taskParams().getUniverseUUID());

    EnablePitrConfig task = createTask(EnablePitrConfig.class);
    task.initialize(params);
    subTaskGroup.addSubTask(task);
    getRunnableTask().addSubTaskGroup(subTaskGroup);
  }

  public void createDisablePitrConfigTask() {
    SubTaskGroup subTaskGroup =
        createSubTaskGroup("DisablePitrConfig", SubTaskGroupType.ConfigureUniverse);
    DisablePitrConfig.Params params = new DisablePitrConfig.Params();
    params.setUniverseUUID(taskParams().getUniverseUUID());
    params.ignoreErrors = true; // Ignore errors to not block upgrade if PITR configs don't exist
    DisablePitrConfig task = createTask(DisablePitrConfig.class);
    task.initialize(params);
    subTaskGroup.addSubTask(task);
    getRunnableTask().addSubTaskGroup(subTaskGroup);
  }

  protected void createSetYBMajorVersionUpgradeCompatibility(
      Universe universe, ServerType serverType, List<NodeDetails> nodes, String flagValue) {
    if (nodes.isEmpty()) {
      return;
    }
    createSetFlagInMemoryTasks(
            nodes,
            serverType,
            (node, params) -> {
              params.force = true;
              Map<String, String> gflags = new HashMap<>();
              gflags.put(GFlagsUtil.YB_MAJOR_VERSION_UPGRADE_COMPATIBILITY, flagValue);
              addUserYsqlPgConfCsv(gflags, universe, node, serverType);
              params.gflags = gflags;
            })
        .setSubTaskGroupType(SubTaskGroupType.UpdatingGFlags);
  }

  /**
   * Adds the node's user ysql_pg_conf_csv, which SetFlagInMemory needs to rebuild the live value
   * when the caller sets only a few flags.
   */
  protected static void addUserYsqlPgConfCsv(
      Map<String, String> gflags, Universe universe, NodeDetails node, ServerType serverType) {
    Cluster cluster = universe.getCluster(node.placementUuid);
    if (cluster == null) {
      // Fail rather than drop the user ysql_pg_conf_csv from the live value.
      throw new IllegalStateException(
          String.format(
              "No cluster for node %s (placementUuid %s) in universe %s",
              node.nodeName, node.placementUuid, universe.getUniverseUUID()));
    }
    addUserYsqlPgConfCsv(
        gflags,
        GFlagsUtil.getGFlagsForNode(
            node, serverType, cluster, universe.getUniverseDetails().clusters));
  }

  protected static void addUserYsqlPgConfCsv(
      Map<String, String> gflags, Map<String, String> nodeGFlags) {
    String userYsqlPgConfCsv = nodeGFlags.getOrDefault(GFlagsUtil.YSQL_PG_CONF_CSV, "");
    if (StringUtils.isNotBlank(userYsqlPgConfCsv)) {
      gflags.put(GFlagsUtil.YSQL_PG_CONF_CSV, userYsqlPgConfCsv);
    }
  }

  public void updateAndPersistAuditLoggingConfigTask() {
    TaskExecutor.SubTaskGroup subTaskGroup =
        createSubTaskGroup("UpdateAndPersistAuditLoggingConfig");
    UpdateAndPersistAuditLoggingConfig task = createTask(UpdateAndPersistAuditLoggingConfig.class);
    task.initialize(taskParams());
    subTaskGroup.addSubTask(task);
    getRunnableTask().addSubTaskGroup(subTaskGroup);
  }

  public void updateAndPersistQueryLoggingConfigTask() {
    TaskExecutor.SubTaskGroup subTaskGroup =
        createSubTaskGroup("UpdateAndPersistQueryLoggingConfig");
    UpdateAndPersistQueryLoggingConfig task = createTask(UpdateAndPersistQueryLoggingConfig.class);
    task.initialize(taskParams());
    subTaskGroup.addSubTask(task);
    getRunnableTask().addSubTaskGroup(subTaskGroup);
  }

  public void updateAndPersistExportTelemetryConfigTask() {
    TaskExecutor.SubTaskGroup subTaskGroup =
        createSubTaskGroup("UpdateAndPersistExportTelemetryConfig", SubTaskGroupType.Provisioning);
    UpdateAndPersistExportTelemetryConfig task =
        createTask(UpdateAndPersistExportTelemetryConfig.class);
    task.initialize(taskParams());
    subTaskGroup.addSubTask(task);
    getRunnableTask().addSubTaskGroup(subTaskGroup);
  }

  // Persist in universe if we want to use clockbound as time source
  protected void createPersistUseClockboundTask() {
    SubTaskGroup persistClockboundSubtaskGroup =
        createSubTaskGroup("PersistUseClockbound", SubTaskGroupType.PersistUseClockbound);
    UniverseTaskParams params = new UniverseTaskParams();
    params.setUniverseUUID(taskParams().getUniverseUUID());
    PersistUseClockbound subtask = createTask(PersistUseClockbound.class);
    subtask.initialize(params);
    persistClockboundSubtaskGroup.addSubTask(subtask);
    getRunnableTask().addSubTaskGroup(persistClockboundSubtaskGroup);
  }

  protected void createPersistCpuCgroupConfiguredTask(Universe universe) {
    createUpdateUniverseFieldsTask(
            u -> {
              boolean configureCgroup = true;
              // If any cluster cannot configure cgroup, set it to false.
              for (Cluster c : u.getUniverseDetails().clusters) {
                for (UUID providerUUID : c.userIntent.getAllProviderUUIDs()) {
                  Provider provider = Provider.getOrBadRequest(providerUUID);
                  boolean configure =
                      Util.configureCgroup(c.userIntent, provider, true, confGetter);
                  configureCgroup = configure && configureCgroup;
                }
              }
              u.getUniverseDetails()
                  .getPrimaryCluster()
                  .userIntent
                  .setCpuCgroupConfigured(configureCgroup);
              if (CollectionUtils.isNotEmpty(u.getUniverseDetails().getReadOnlyClusters())) {
                u.getUniverseDetails()
                    .getReadOnlyClusters()
                    .get(0)
                    .userIntent
                    .setCpuCgroupConfigured(configureCgroup);
              }
            })
        .setSubTaskGroupType(SubTaskGroupType.Provisioning);
  }

  protected SubTaskGroup createPersistMultiTenancyTask(
      UniverseDefinitionTaskParams.UserIntent.MultiTenancyConfig multiTenancy) {
    SubTaskGroup subTaskGroup =
        createSubTaskGroup("PersistEnableMultiTenancy", SubTaskGroupType.PersistEnableMultiTenancy);
    PersistEnableMultiTenancy.Params params = new PersistEnableMultiTenancy.Params();
    params.setUniverseUUID(taskParams().getUniverseUUID());
    params.multiTenancy = multiTenancy;
    PersistEnableMultiTenancy subtask = createTask(PersistEnableMultiTenancy.class);
    subtask.initialize(params);
    subtask.setUserTaskUUID(getUserTaskUUID());
    subTaskGroup.addSubTask(subtask);
    getRunnableTask().addSubTaskGroup(subTaskGroup);
    return subTaskGroup;
  }

  protected void updateUniverseHttpsEnabledUI(int nodeToNodeChange) {
    boolean isNodeUIHttpsEnabled =
        confGetter.getConfForScope(getUniverse(), UniverseConfKeys.nodeUIHttpsEnabled);
    // HTTPS_ENABLED_UI will piggyback node-to-node encryption.
    if (nodeToNodeChange != 0) {
      String httpsEnabledUI =
          (nodeToNodeChange > 0
                  && Universe.shouldEnableHttpsUI(
                      true, getStoredUserIntent().ybSoftwareVersion, isNodeUIHttpsEnabled))
              ? "true"
              : "false";
      saveUniverseDetails(
          u -> {
            u.updateConfig(ImmutableMap.of(Universe.HTTPS_ENABLED_UI, httpsEnabledUI));
          });
    }
  }

  protected void createUniverseSetTlsParamsTask(
      UUID universeUUID,
      boolean enableNodeToNodeEncrypt,
      boolean enableClientToNodeEncrypt,
      boolean allowInsecure,
      boolean rootAndClientRootCASame,
      UUID rootCA,
      UUID clientRootCA) {
    SubTaskGroup subTaskGroup =
        createSubTaskGroup("UniverseSetTlsParams", SubTaskGroupType.ConfigureUniverse);
    UniverseSetTlsParams.Params params = new UniverseSetTlsParams.Params();
    params.setUniverseUUID(universeUUID);
    params.enableNodeToNodeEncrypt = enableNodeToNodeEncrypt;
    params.enableClientToNodeEncrypt = enableClientToNodeEncrypt;
    params.allowInsecure = allowInsecure;
    params.clientRootCA = clientRootCA;
    params.rootAndClientRootCASame = rootAndClientRootCASame;
    params.rootCA = rootCA;
    UniverseSetTlsParams task = createTask(UniverseSetTlsParams.class);
    task.initialize(params);
    subTaskGroup.addSubTask(task);
    subTaskGroup.setSubTaskGroupType(SubTaskGroupType.ConfigureUniverse);
    getRunnableTask().addSubTaskGroup(subTaskGroup);
  }

  protected void createUniverseUpdateRootCertTask(UpdateRootCertAction updateAction) {
    createUniverseUpdateRootCertTask(updateAction, null /* temporaryRootCAUUID */);
  }

  protected void createUniverseUpdateRootCertTask(
      UpdateRootCertAction updateAction, UUID temporaryRootCAUUID) {
    SubTaskGroup subTaskGroup =
        createSubTaskGroup("UniverseUpdateRootCert", SubTaskGroupType.ConfigureUniverse);
    UniverseUpdateRootCert.Params params = new UniverseUpdateRootCert.Params();
    params.setUniverseUUID(taskParams().getUniverseUUID());
    params.rootCA = taskParams().rootCA;
    params.action = updateAction;
    params.temporaryRootCAUUID = temporaryRootCAUUID;
    UniverseUpdateRootCert task = createTask(UniverseUpdateRootCert.class);
    task.initialize(params);
    subTaskGroup.addSubTask(task);
    subTaskGroup.setSubTaskGroupType(SubTaskGroupType.ConfigureUniverse);
    getRunnableTask().addSubTaskGroup(subTaskGroup);
  }

  protected boolean createCapacityReservationsIfNeeded(
      Set<NodeDetails> nodeDetailsSet,
      CapacityReservationUtil.OperationType operationType,
      Predicate<NodeDetails> nodeFilter) {
    if (nodeDetailsSet.isEmpty()) {
      return false;
    }
    Universe universe = getUniverse();
    AtomicBoolean result = new AtomicBoolean();
    Map<UUID, List<NodeDetails>> nodesByProvider =
        nodeDetailsSet.stream()
            .collect(
                Collectors.groupingBy(
                    n -> {
                      Cluster cluster = taskParams().getClusterByUuid(n.placementUuid);
                      if (cluster == null) {
                        cluster = universe.getCluster(n.placementUuid);
                      }
                      return cluster.getProviderUUIDForNode(n);
                    }));
    nodesByProvider.forEach(
        (providerUUID, nodes) -> {
          Provider provider = Provider.getOrBadRequest(providerUUID);
          if (CapacityReservationUtil.isReservationSupported(confGetter, provider, operationType)) {
            Set<NodeDetails> currentlyAffectedNodes =
                findNodesInUniverse(universe, new HashSet<>(nodes))
                    .filter(nodeFilter)
                    .collect(Collectors.toSet());
            if (!currentlyAffectedNodes.isEmpty()) {
              // If current nodes are already in target state (that's a retry),
              // we don't need to create/update capacity reservations.
              Map<String, String> nodeToInstanceTypeMap =
                  nodeDetailsSet.stream()
                      .collect(
                          Collectors.toMap(
                              n -> n.nodeName,
                              n -> {
                                Cluster cluster = taskParams().getClusterByUuid(n.placementUuid);
                                if (cluster == null) {
                                  cluster = universe.getCluster(n.placementUuid);
                                }
                                return cluster.userIntent.getInstanceTypeForNode(n);
                              }));
              createCapacityReservationTask(providerUUID, nodeToInstanceTypeMap, nodes);
            }
            // But still need to release capacity reservations though.
            result.set(true);
          }
        });
    return result.get();
  }

  /**
   * Fails if capacity reservation is enabled for an OCI provider and a target instance type of the
   * nodes cannot be reserved in the node's availability domain. Listing failures are only logged
   * because the reservation step surfaces them anyway.
   */
  protected void validateOciCapacityReservationInstanceTypes(
      Universe universe,
      Collection<NodeDetails> nodes,
      CapacityReservationUtil.OperationType operationType) {
    Map<UUID, Map<UUID, Set<String>>> typesByZoneByProvider = new HashMap<>();
    for (NodeDetails node : nodes) {
      Cluster cluster = taskParams().getClusterByUuid(node.placementUuid);
      if (cluster == null) {
        cluster = universe.getCluster(node.placementUuid);
      }
      typesByZoneByProvider
          .computeIfAbsent(cluster.getProviderUUIDForNode(node), k -> new HashMap<>())
          .computeIfAbsent(node.azUuid, k -> new TreeSet<>())
          .add(cluster.userIntent.getInstanceTypeForNode(node));
    }
    List<String> errors = new ArrayList<>();
    typesByZoneByProvider.forEach(
        (providerUUID, typesByZone) -> {
          Provider provider = Provider.getOrBadRequest(providerUUID);
          if (provider.getCloudCode() != CloudType.oci
              || !CapacityReservationUtil.isReservationSupported(
                  confGetter, provider, operationType)) {
            return;
          }
          CloudAPI cloudAPI =
              getInstanceOf(CloudAPI.Factory.class).get(provider.getCloudCode().name());
          typesByZone.forEach(
              (azUuid, instanceTypes) -> {
                AvailabilityZone zone = AvailabilityZone.getOrBadRequest(azUuid);
                Set<String> supported;
                try {
                  supported =
                      cloudAPI.getCapacityReservationSupportedInstanceTypes(
                          provider, zone.getRegion().getCode(), zone.getCode());
                } catch (RuntimeException e) {
                  log.warn(
                      "Skipping capacity reservation instance type check for zone {}",
                      zone.getCode(),
                      e);
                  return;
                }
                for (String instanceType : instanceTypes) {
                  if (!supported.contains(instanceType)) {
                    errors.add(String.format("%s in zone %s", instanceType, zone.getCode()));
                  }
                }
              });
        });
    if (!errors.isEmpty()) {
      throw new PlatformServiceException(
          BAD_REQUEST,
          "Capacity reservation is enabled but these instance types cannot be reserved: "
              + String.join(", ", errors));
    }
  }

  protected void createCapacityReservationTask(
      UUID providerUUID,
      Map<String, String> nodeToInstanceType,
      Collection<NodeDetails> nodesToProvision) {
    TaskExecutor.SubTaskGroup subTaskGroup = createSubTaskGroup("CapacityReservation");
    DoCapacityReservation.Params params = new DoCapacityReservation.Params();
    params.setUniverseUUID(taskParams().getUniverseUUID());
    params.providerUUID = providerUUID;
    params.nodeToInstanceType = nodeToInstanceType;
    params.nodes = new ArrayList<>(nodesToProvision);
    // Create the task.
    DoCapacityReservation task = createTask(DoCapacityReservation.class);
    task.initialize(params);
    // Add it to the task list.
    subTaskGroup.addSubTask(task);
    // Add the task list to the task queue.
    getRunnableTask().addSubTaskGroup(subTaskGroup);
  }

  protected void createDeleteCapacityReservationTask() {
    createDeleteCapacityReservationTask(true /* deleteOnlyIfFullyUtilized */);
  }

  protected void createDeleteCapacityReservationTask(boolean deleteOnlyIfFullyUtilized) {
    createDeleteCapacityReservationTask(deleteOnlyIfFullyUtilized, false /* ignoreErrors */);
  }

  protected void createDeleteCapacityReservationTask(
      boolean deleteOnlyIfFullyUtilized, boolean ignoreErrors) {
    TaskExecutor.SubTaskGroup subTaskGroup = createSubTaskGroup("ReleaseCapacityReservation");
    DeleteCapacityReservation.Params params = new DeleteCapacityReservation.Params();
    params.setUniverseUUID(taskParams().getUniverseUUID());
    params.deleteOnlyIfFullyUtilized = deleteOnlyIfFullyUtilized;
    params.ignoreErrors = ignoreErrors;
    // Create the task.
    DeleteCapacityReservation task = createTask(DeleteCapacityReservation.class);
    task.initialize(params);
    // Add it to the task list.
    subTaskGroup.addSubTask(task);
    // Add the task list to the task queue.
    getRunnableTask().addSubTaskGroup(subTaskGroup);
  }

  /**
   * Creates the load balancers that the cluster calls for, or reconciles the ones that exist,
   * including their zones and tags. Call it before node creation, so that a permission error fails
   * the task before YBA creates VMs.
   */
  protected void createEnsureManagedLoadBalancerTasks(Cluster cluster) {
    createEnsureManagedLoadBalancerTasks(
        cluster,
        ManagedLoadBalancerUtil.planLoadBalancers(
            cluster, getUniverse().getUniverseDetails().getManagedLoadBalancerState()));
  }

  protected void createEnsureManagedLoadBalancerTasks(
      Cluster cluster, List<ManagedLoadBalancer> lbs) {
    if (lbs.isEmpty()) {
      return;
    }
    Universe universe = getUniverse();
    UUID customerUUID = Customer.get(universe.getCustomerId()).getUuid();
    SubTaskGroup subTaskGroup =
        createSubTaskGroup("EnsureManagedLoadBalancer", SubTaskGroupType.Provisioning);
    for (ManagedLoadBalancer lb : lbs) {
      Region region = Region.getOrBadRequest(lb.getRegionUuid());
      UUID providerUUID = region.getProvider().getUuid();
      EnsureManagedLoadBalancer.Params params = new EnsureManagedLoadBalancer.Params();
      params.setUniverseUUID(universe.getUniverseUUID());
      params.clusterUUID = cluster.uuid;
      params.providerUUID = providerUUID;
      params.regionUUID = lb.getRegionUuid();
      params.regionCode = region.getCode();
      params.lbName = lb.getName();
      params.scheme = lb.getScheme();
      params.azUUIDs = lb.getAzUuids();
      params.tags =
          ManagedLoadBalancerUtil.getTags(
              universe.getUniverseUUID(),
              cluster.userIntent.universeName,
              customerUUID,
              cluster.userIntent.getInstanceTagsForProvider(providerUUID));
      EnsureManagedLoadBalancer task = createTask(EnsureManagedLoadBalancer.class);
      task.initialize(params);
      subTaskGroup.addSubTask(task);
    }
    getRunnableTask().addSubTaskGroup(subTaskGroup);
  }

  /**
   * The saved load balancers that the filter accepts and that {@link
   * #createDeleteManagedLoadBalancerTasks} would delete. One a zone still names with lbName stays:
   * a takeover clears lbName only on success, so until then it is the user's.
   */
  protected List<ManagedLoadBalancer> getManagedLoadBalancersToDelete(
      Predicate<ManagedLoadBalancer> filter) {
    Universe universe = getUniverse();
    ManagedLoadBalancerState state = universe.getUniverseDetails().getManagedLoadBalancerState();
    if (state == null) {
      return Collections.emptyList();
    }
    return state.getLoadBalancers().stream()
        .filter(filter)
        .filter(
            lb ->
                !ManagedLoadBalancerUtil.isNamedByZones(
                    universe.getCluster(lb.getClusterUuid()), lb))
        .collect(Collectors.toList());
  }

  /** Deletes the load balancers {@link #getManagedLoadBalancersToDelete} returns. */
  protected void createDeleteManagedLoadBalancerTasks(
      Predicate<ManagedLoadBalancer> filter, boolean ignoreErrors) {
    SubTaskGroup subTaskGroup =
        createSubTaskGroup("DeleteManagedLoadBalancer", SubTaskGroupType.RemovingUnusedServers);
    for (ManagedLoadBalancer lb : getManagedLoadBalancersToDelete(filter)) {
      Region region = Region.getOrBadRequest(lb.getRegionUuid());
      DeleteManagedLoadBalancer.Params params = new DeleteManagedLoadBalancer.Params();
      params.setUniverseUUID(taskParams().getUniverseUUID());
      params.clusterUUID = lb.getClusterUuid();
      params.providerUUID = region.getProvider().getUuid();
      params.regionUUID = lb.getRegionUuid();
      params.regionCode = region.getCode();
      params.lbName = lb.getName();
      params.ignoreErrors = ignoreErrors;
      DeleteManagedLoadBalancer task = createTask(DeleteManagedLoadBalancer.class);
      task.initialize(params);
      subTaskGroup.addSubTask(task);
    }
    if (subTaskGroup.getSubTaskCount() > 0) {
      getRunnableTask().addSubTaskGroup(subTaskGroup);
    }
  }

  /**
   * Retries the delete of load balancers whose cluster is gone, which a forced read replica delete
   * leaves when its cloud delete fails. Errors are ignored, so the caller can't fail on a load
   * balancer it doesn't use, and the entry stays for the next try.
   */
  protected void createDeleteOrphanedManagedLoadBalancerTasks() {
    Universe universe = getUniverse();
    createDeleteManagedLoadBalancerTasks(
        lb -> universe.getCluster(lb.getClusterUuid()) == null, true /* ignoreErrors */);
  }

  /**
   * Restarts, one at a time, the tservers whose YSQL or YCQL proxy doesn't listen where its gflags
   * now say: GFlagsUtil binds the proxies of a GCP cluster with a load balancer to 0.0.0.0. A node
   * whose running proxies already match is skipped. Plan it after the new settings are saved.
   */
  protected void createRebindProxiesTasks() {
    createRebindProxiesTasks(
        getUniverse().getUniverseDetails().clusters.stream()
            .map(c -> c.uuid)
            .collect(Collectors.toSet()),
        Collections.emptySet(),
        nodeName -> false);
  }

  /**
   * Whether a tserver's cert lacks the load balancer names that the universe holds when the test
   * runs. Only run time knows: ensure gives a load balancer deleted outside YBA a new address. A
   * cert with no recorded names counts as stale.
   */
  protected Predicate<String> isLoadBalancerCertStale() {
    return nodeName -> {
      Universe universe = getUniverse();
      UniverseDefinitionTaskParams details = universe.getUniverseDetails();
      ManagedLoadBalancerState state = details.getManagedLoadBalancerState();
      return state == null
          || !ManagedLoadBalancerUtil.getCertNameSet(details, universe.getNode(nodeName))
              .equals(state.getCertNames().get(nodeName));
    };
  }

  /**
   * Live tservers of target's clusters that hasLoadBalancer accepts, whose client cert YBA signs:
   * client TLS on, self-signed client root CA. Which of them get a new cert is decided at run time,
   * after ensure saves the addresses.
   */
  protected Set<String> getLoadBalancerCertNodes(
      UniverseDefinitionTaskParams target, Predicate<Cluster> hasLoadBalancer) {
    UniverseDefinitionTaskParams details = getUniverse().getUniverseDetails();
    CertificateInfo clientCa =
        details.getClientRootCA() == null ? null : CertificateInfo.get(details.getClientRootCA());
    if (clientCa == null || clientCa.getCertType() != CertConfigType.SelfSigned) {
      return Set.of();
    }
    return target.clusters.stream()
        .filter(cluster -> cluster.userIntent.enableClientToNodeEncrypt)
        .filter(hasLoadBalancer)
        .flatMap(cluster -> target.getNodesInCluster(cluster.uuid).stream())
        .filter(n -> n.isTserver && n.state == NodeState.Live)
        .map(n -> n.nodeName)
        .collect(Collectors.toSet());
  }

  /**
   * Copies a reissued client-facing cert to each of nodeNames whose cert is stale when the copy
   * starts. A tserver loads it when createRebindProxiesTasks restarts it.
   */
  protected void createLoadBalancerCertCopyTasks(
      Set<String> nodeNames, Predicate<String> isCertStale) {
    // Processes keep the old cert until they restart; same CA, so TLS works in between. The
    // restart records the names: recorded here, a retry would skip a tserver not yet restarted.
    planToRunOnlyIf(
        t -> isCertStale.test(t.getTaskParams().path("nodeName").asText()),
        () ->
            createCertUpdateTasks(
                getUniverse().getNodes().stream()
                    .filter(n -> nodeNames.contains(n.nodeName))
                    .collect(Collectors.toList()),
                NodeManager.CertRotateAction.ROTATE_CERTS,
                SubTaskGroupType.RotatingCert,
                CertsRotateParams.CertRotationType.None,
                CertsRotateParams.CertRotationType.ServerCert,
                params -> params.skipLoadBalancerCertRecord = true));
  }

  /**
   * Restarts live tservers one at a time: rebind nodes of clusterUuids (gflags rewritten), and
   * certNodeNames whose cert is stale when the restart starts (to load the copied cert). A node in
   * both restarts once.
   */
  protected void createRebindProxiesTasks(
      Set<UUID> clusterUuids, Set<String> certNodeNames, Predicate<String> isCertStale) {
    Universe universe = getUniverse();
    boolean cloudEnabled =
        confGetter.getConfForScope(
            Customer.get(universe.getCustomerId()), CustomerConfKeys.cloudEnabled);
    boolean restarts = !certNodeNames.isEmpty();
    for (Cluster cluster : universe.getUniverseDetails().clusters) {
      boolean rebindCluster =
          clusterUuids.contains(cluster.uuid) && GFlagsUtil.listensOnLoadBalancerAddress(cluster);
      restarts |= rebindCluster;
      for (NodeDetails node : universe.getNodesInCluster(cluster.uuid)) {
        if (!node.isTserver || node.state != NodeState.Live) {
          continue;
        }
        boolean certNode = certNodeNames.contains(node.nodeName);
        if (rebindCluster && needsProxyRebind(universe, cluster, node, cloudEnabled)) {
          // A rollback can't undo a restart: it would leave proxies on 0.0.0.0, and a tserver
          // whose restart failed stays leader-blacklisted until a retry clears it below. The cert
          // copy marks a cert-only restart.
          createMarkRollbackUnsafeTaskOnce();
          createTserverRestartTasks(node, true /* rebind */, certNode);
        } else if (certNode) {
          planToRunOnlyIf(
              t -> isCertStale.test(node.nodeName),
              () -> createTserverRestartTasks(node, false /* rebind */, true /* certNode */));
        }
      }
    }
    // A restart that failed after its stop left the tserver leader-blacklisted, and a retry skips
    // it once its proxies and its cert match.
    if (restarts && !isFirstTry()) {
      clearLeaderBlacklistIfAvailable(SubTaskGroupType.StartingNodeProcesses);
    }
  }

  private void createTserverRestartTasks(NodeDetails node, boolean rebind, boolean certNode) {
    List<NodeDetails> nodes = Collections.singletonList(node);
    Set<ServerType> tserver = EnumSet.of(ServerType.TSERVER);
    createCheckNodesAreSafeToTakeDownTask(
        Collections.singletonList(UpgradeTaskBase.MastersAndTservers.from(node, tserver)),
        null /* targetSoftwareVersion */,
        false /* fallbackToSingleSplits */);
    stopProcessesOnNodes(
        nodes,
        tserver,
        false /* removeMasterFromQuorum */,
        false /* deconfigure */,
        false /* flushTablets */,
        false /* ignoreStopError */,
        SubTaskGroupType.StoppingNodeProcesses);
    if (rebind) {
      createGFlagsOverrideTasks(nodes, ServerType.TSERVER);
    }
    startProcessesOnNode(
        node,
        tserver,
        SubTaskGroupType.StartingNodeProcesses,
        false /* addMasterToQuorum */,
        true /* wasStopped */,
        true /* waitForServerReady */);
    // Followers catch up before the next stop, so no tablet loses its majority.
    if (isFollowerLagCheckEnabled()) {
      createCheckFollowerLagTask(node, ServerType.TSERVER)
          .setSubTaskGroupType(SubTaskGroupType.StartingNodeProcesses);
    }
    // Last: until it runs, the cert counts as stale, so a retry restarts the tserver again.
    if (certNode) {
      createUpdateUniverseFieldsTask(
              u -> {
                UniverseDefinitionTaskParams details = u.getUniverseDetails();
                Set<String> names =
                    ManagedLoadBalancerUtil.getCertNameSet(details, u.getNode(node.nodeName));
                details.updateManagedLoadBalancerState(
                    state -> state.getCertNames().put(node.nodeName, names));
              })
          .setSubTaskGroupType(SubTaskGroupType.StartingNodeProcesses);
    }
  }

  @Nullable private Predicate<ITask> plannedShouldRun;

  // Each group that planner adds runs only if shouldRun holds when the group starts. Reaches the
  // groups of helpers that don't return them, such as stopProcessesOnNodes.
  private void planToRunOnlyIf(Predicate<ITask> shouldRun, Runnable planner) {
    Predicate<ITask> outer = plannedShouldRun;
    plannedShouldRun = outer == null ? shouldRun : outer.and(shouldRun);
    try {
      planner.run();
    } finally {
      plannedShouldRun = outer;
    }
  }

  @Override
  protected SubTaskGroup createSubTaskGroup(
      String name, SubTaskGroupType defaultSubTaskGroupType, boolean ignoreErrors) {
    SubTaskGroup group = super.createSubTaskGroup(name, defaultSubTaskGroupType, ignoreErrors);
    return plannedShouldRun == null ? group : group.setShouldRunPredicate(plannedShouldRun);
  }

  private boolean needsProxyRebind(
      Universe universe, Cluster cluster, NodeDetails node, boolean cloudEnabled) {
    Map<String, String> target =
        GFlagsUtil.calculateFinalGFlags(
            node,
            getAnsibleConfigureServerParams(
                cluster.userIntent,
                node,
                ServerType.TSERVER,
                UpgradeTaskType.GFlags,
                UpgradeTaskSubType.None),
            cluster.userIntent,
            universe,
            GFlagsUtil.getGFlagsForNode(
                node, ServerType.TSERVER, cluster, universe.getUniverseDetails().clusters),
            config,
            confGetter);
    Map<String, String> running =
        GFlagsUtil.getActualGFlags(
            node,
            ServerType.TSERVER,
            universe,
            true /* inMemory */,
            nodeUniverseManager,
            nodeUIApiHelper,
            cloudEnabled);
    // Unknown: a restart is safe, a skip may leave the load balancer unable to connect.
    if (running == null) {
      return true;
    }
    return Stream.of(GFlagsUtil.PSQL_PROXY_BIND_ADDRESS, GFlagsUtil.CSQL_PROXY_BIND_ADDRESS)
        .filter(target::containsKey)
        .anyMatch(flag -> !Objects.equals(target.get(flag), running.get(flag)));
  }

  protected void createTablespacesTasks(
      Collection<UniverseDefinitionTaskParams.PartitionInfo> partitionInfos,
      boolean ignoreCurrentPlacement) {
    List<TableSpaceStructures.TableSpaceInfo> tableSpaceInfoList =
        partitionInfos.stream()
            .map(TableSpaceUtil::partitionToTablespace)
            .collect(Collectors.toList());
    if (!tableSpaceInfoList.isEmpty()) {
      CreateTableSpaces.Params taskParams = new CreateTableSpaces.Params();
      taskParams.setUniverseUUID(getUniverse().getUniverseUUID());
      taskParams.tablespaceInfos = tableSpaceInfoList;
      taskParams.ignoreCurrentPlacement = ignoreCurrentPlacement;
      taskParams.onlyLiveNodes = false;
      TaskExecutor.SubTaskGroup subTaskGroup = createSubTaskGroup("CreateTablespaces");
      CreateTableSpaces task = createTask(CreateTableSpaces.class);
      task.initialize(taskParams);
      task.setUserTaskUUID(getUserTaskUUID());
      subTaskGroup.addSubTask(task);
      getRunnableTask().addSubTaskGroup(subTaskGroup);
    } else {
      log.debug("No tablespaces provided");
    }
  }

  protected void createMoveTablesTasks(
      Collection<UniverseDefinitionTaskParams.PartitionInfo> toMove) {

    MoveTablesTask.Params taskParams = new MoveTablesTask.Params();
    taskParams.setUniverseUUID(getUniverse().getUniverseUUID());
    taskParams.partitionInfos = toMove;
    TaskExecutor.SubTaskGroup subTaskGroup = createSubTaskGroup("ModifyTablespaces");
    MoveTablesTask task = createTask(MoveTablesTask.class);
    task.initialize(taskParams);
    task.setUserTaskUUID(getUserTaskUUID());
    subTaskGroup.addSubTask(task);
    getRunnableTask().addSubTaskGroup(subTaskGroup);
  }

  protected void createDropTablespacesTask(Set<String> tablespaces) {
    DropTablespacesTask.Params taskParams = new DropTablespacesTask.Params();
    taskParams.setUniverseUUID(getUniverse().getUniverseUUID());
    taskParams.tablespaceNames = tablespaces;
    TaskExecutor.SubTaskGroup subTaskGroup = createSubTaskGroup("ModifyTablespaces");
    DropTablespacesTask task = createTask(DropTablespacesTask.class);
    task.initialize(taskParams);
    task.setUserTaskUUID(getUserTaskUUID());
    subTaskGroup.addSubTask(task);
    getRunnableTask().addSubTaskGroup(subTaskGroup);
  }

  protected void createTablespaceValidationOnRemoveTask(UUID clusterUUID) {
    List<NodeDetails> removedNodes =
        taskParams().getNodesInCluster(clusterUUID).stream()
            .filter(n -> n.state == NodeDetails.NodeState.ToBeRemoved)
            .collect(Collectors.toList());
    if (removedNodes.isEmpty()) {
      return;
    }
    doInPrecheckSubTaskGroup(
        "TablespaceValidationOnRemove",
        subTaskGroup -> {
          CheckTabletsMovementAvailable.Params params = new CheckTabletsMovementAvailable.Params();
          params.setUniverseUUID(taskParams().getUniverseUUID());
          params.clusterUUID = clusterUUID;
          params.removedNodes = removedNodes;
          params.targetGeoPartitions = taskParams().getClusterByUuid(clusterUUID).getPartitions();
          CheckTabletsMovementAvailable task = createTask(CheckTabletsMovementAvailable.class);
          task.initialize(params);
          subTaskGroup.addSubTask(task);
        });
  }

  protected void clearCapacityReservationOnError(Throwable t, Universe universe) {
    if (universe.getUniverseDetails().getCapacityReservationState() != null
        && !universe.getUniverseDetails().getCapacityReservationState().isEmpty()) {
      try {
        setTaskQueueAndRun(
            () -> createDeleteCapacityReservationTask(false /* deleteOnlyIfFullyUtilized */));
      } catch (Exception ignored) {
        // Not throwing exception that will overwrite the current one.
        log.error("Failed to delete capacity reservations", ignored);
        t.addSuppressed(ignored);
      }
    }
  }

  protected void createCheckTabletsMovementAvailableTask(String nodeName) {
    doInPrecheckSubTaskGroup(
        "CheckTabletsMovementAvailable",
        subTaskGroup -> {
          CheckTabletsMovementAvailableForNode.Params params =
              new CheckTabletsMovementAvailableForNode.Params();
          params.setUniverseUUID(taskParams().getUniverseUUID());
          params.nodeName = nodeName;
          CheckTabletsMovementAvailableForNode task =
              createTask(CheckTabletsMovementAvailableForNode.class);
          task.initialize(params);
          subTaskGroup.addSubTask(task);
        });
  }

  /**
   * Check if any of the given nodes has or may have a duplicate instance in the cloud.
   *
   * @param universe the universe.
   * @param nodes the nodes to check.
   * @return the subtask group with the check tasks.
   */
  protected SubTaskGroup createCheckDuplicateInstances(
      Universe universe, Collection<NodeDetails> nodes) {
    return doInPrecheckSubTaskGroup(
        "CheckDuplicateInstances",
        subTaskGroup -> {
          for (NodeDetails node : nodes) {
            Cluster cluster = universe.getCluster(node.placementUuid);
            CloudType cloudType = cluster.getProviderCloudType(node);
            if (!cloudType.isPublicCloud()) {
              log.debug(
                  "Skipping duplicate instance check for non-CSP node {} in cluster {}",
                  node.nodeName,
                  cluster.uuid);
              continue;
            }
            UserIntent userIntent =
                universe.getUniverseDetails().getClusterByUuid(node.placementUuid).userIntent;
            if (userIntent == null) {
              log.warn(
                  "User intent is null for cluster {}. Skipping duplicate instance check for node"
                      + " {}",
                  cluster.uuid,
                  node.nodeName);
              continue;
            }
            CheckDuplicateInstance.Params params = new CheckDuplicateInstance.Params();
            params.deviceInfo = userIntent.evaluateDeviceInfoForNode(node);
            params.azUuid = node.azUuid;
            params.placementUuid = node.placementUuid;
            params.nodeName = node.nodeName;
            params.nodeUuid = node.nodeUuid;
            params.nodeState = node.state;
            params.setUniverseUUID(taskParams().getUniverseUUID());
            CheckDuplicateInstance task = createTask(CheckDuplicateInstance.class);
            task.initialize(params);
            subTaskGroup.addSubTask(task);
          }
        });
  }

  /**
   * Persists software upgrade AZ progress to universe {@code prevYBSoftwareConfig}. When {@code
   * pauseAfter} is true, the subtask group pauses after this step (canary).
   */
  protected SubTaskGroup createSaveSoftwareUpgradeProgressTask(
      boolean isCanaryUpgrade,
      CanaryPauseState canaryPauseState,
      List<AZUpgradeState> masterAZUpgradeStatesList,
      List<AZUpgradeState> tserverAZUpgradeStatesList,
      boolean pauseAfter) {
    return createSaveSoftwareUpgradeProgressTask(
        isCanaryUpgrade,
        canaryPauseState,
        masterAZUpgradeStatesList,
        tserverAZUpgradeStatesList,
        pauseAfter,
        false /* markMasterPauseCompleted */);
  }

  protected SubTaskGroup createSaveSoftwareUpgradeProgressTask(
      boolean isCanaryUpgrade,
      CanaryPauseState canaryPauseState,
      List<AZUpgradeState> masterAZUpgradeStatesList,
      List<AZUpgradeState> tserverAZUpgradeStatesList,
      boolean pauseAfter,
      boolean markMasterPauseCompleted) {
    SubTaskGroup subTaskGroup =
        createSubTaskGroup("SaveSoftwareUpgradeProgress", SubTaskGroupType.UpgradingSoftware);
    if (pauseAfter) {
      subTaskGroup.setPausedAfter(true);
    }
    SaveSoftwareUpgradeProgress.Params params = new SaveSoftwareUpgradeProgress.Params();
    params.setUniverseUUID(taskParams().getUniverseUUID());
    params.isCanaryUpgrade = isCanaryUpgrade;
    params.canaryPauseState = canaryPauseState;
    params.masterAZUpgradeStatesList =
        masterAZUpgradeStatesList != null
            ? new ArrayList<>(masterAZUpgradeStatesList)
            : new ArrayList<>();
    params.tserverAZUpgradeStatesList =
        tserverAZUpgradeStatesList != null
            ? new ArrayList<>(tserverAZUpgradeStatesList)
            : new ArrayList<>();
    params.pauseAfter = pauseAfter;
    params.markMasterPauseCompleted = markMasterPauseCompleted;
    SaveSoftwareUpgradeProgress task = createTask(SaveSoftwareUpgradeProgress.class);
    task.initialize(params);
    subTaskGroup.addSubTask(task);
    getRunnableTask().addSubTaskGroup(subTaskGroup);
    return subTaskGroup;
  }

  /** Clears software upgrade AZ progress fields in {@code prevYBSoftwareConfig} (task API). */
  protected void createClearSoftwareUpgradeProgressTask() {
    createSaveSoftwareUpgradeProgressTask(
        false, null, Collections.emptyList(), Collections.emptyList(), false);
  }

  protected TaskExecutor.SubTaskGroup createConfigureOOMServiceSubtasks(
      AdditionalServicesStateData additionalServicesStateData, Collection<NodeDetails> nodes) {
    TaskExecutor.SubTaskGroup subTaskGroup = createSubTaskGroup("ConfigureOOMServiceOnNodes");
    for (NodeDetails node : nodes) {
      ConfigureOOMServiceOnNode.Params params = new ConfigureOOMServiceOnNode.Params();
      params.earlyoomConfig = additionalServicesStateData.getEarlyoomConfig();
      params.earlyoomEnabled = additionalServicesStateData.isEarlyoomEnabled();
      params.nodeName = node.nodeName;
      params.setUniverseUUID(taskParams().getUniverseUUID());
      ConfigureOOMServiceOnNode task = createTask(ConfigureOOMServiceOnNode.class);
      task.initialize(params);
      task.setUserTaskUUID(getUserTaskUUID());
      subTaskGroup.addSubTask(task);
    }
    getRunnableTask().addSubTaskGroup(subTaskGroup);
    return subTaskGroup;
  }

  /**
   * Which nodes may be force-destroyed: only onprem ones, where a failed cleanup leaves the node
   * instance decommissioned. On a cloud, a failed terminate fails the task so the node stays
   * tracked and blacklisted. A retry is safe because destroy succeeds when the instance is already
   * gone.
   */
  protected static Function<NodeDetails, Boolean> forceDestroyOnlyOnOnprem(Universe universe) {
    Function<NodeDetails, Provider> providerGetter = Util.getProviderGetter(universe);
    return node -> providerGetter.apply(node).getCloudCode() == CloudType.onprem;
  }
}
