// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.forms;

import static play.mvc.Http.Status.BAD_REQUEST;

import com.fasterxml.jackson.annotation.*;
import com.fasterxml.jackson.core.JsonProcessingException;
import com.fasterxml.jackson.databind.JsonNode;
import com.fasterxml.jackson.databind.annotation.JsonDeserialize;
import com.fasterxml.jackson.databind.node.ObjectNode;
import com.fasterxml.jackson.databind.util.StdConverter;
import com.google.common.base.Strings;
import com.google.common.collect.ImmutableSet;
import com.google.common.collect.Iterables;
import com.yugabyte.yw.cloud.PublicCloudConstants;
import com.yugabyte.yw.cloud.PublicCloudConstants.Architecture;
import com.yugabyte.yw.commissioner.Common.CloudType;
import com.yugabyte.yw.commissioner.tasks.UniverseTaskBase;
import com.yugabyte.yw.commissioner.tasks.UniverseTaskBase.ServerType;
import com.yugabyte.yw.commissioner.tasks.XClusterConfigTaskBase;
import com.yugabyte.yw.common.DeltaEvaluator.DeltaRetainLatest;
import com.yugabyte.yw.common.PlacementInfoUtil;
import com.yugabyte.yw.common.PlatformServiceException;
import com.yugabyte.yw.common.Util;
import com.yugabyte.yw.common.gflags.GFlagsUtil;
import com.yugabyte.yw.common.gflags.SpecificGFlags;
import com.yugabyte.yw.common.operator.KubernetesResourceDetails;
import com.yugabyte.yw.models.AvailabilityZone;
import com.yugabyte.yw.models.Provider;
import com.yugabyte.yw.models.Region;
import com.yugabyte.yw.models.XClusterConfig;
import com.yugabyte.yw.models.common.YbaApi;
import com.yugabyte.yw.models.common.YbaApi.YbaApiVisibility;
import com.yugabyte.yw.models.helpers.*;
import com.yugabyte.yw.models.helpers.exporters.audit.*;
import com.yugabyte.yw.models.helpers.exporters.metrics.*;
import com.yugabyte.yw.models.helpers.exporters.query.*;
import io.ebean.annotation.EnumValue;
import io.swagger.annotations.ApiModel;
import io.swagger.annotations.ApiModelProperty;
import io.swagger.annotations.ApiModelProperty.AccessMode;
import java.io.File;
import java.util.*;
import java.util.function.Consumer;
import java.util.function.Function;
import java.util.stream.Collectors;
import java.util.stream.Stream;
import javax.annotation.Nullable;
import javax.validation.constraints.NotNull;
import javax.validation.constraints.Size;
import lombok.Data;
import lombok.Getter;
import lombok.Setter;
import lombok.ToString;
import lombok.extern.slf4j.Slf4j;
import org.apache.commons.collections4.CollectionUtils;
import org.apache.commons.collections4.MapUtils;
import org.apache.commons.lang3.StringUtils;
import org.apache.commons.lang3.builder.HashCodeBuilder;
import play.data.validation.Constraints;
import play.libs.Json;

/**
 * This class captures the user intent for creation of the universe. Note some nuances in the way
 * the intent is specified.
 *
 * <p>Single AZ deployments: Exactly one region should be specified in the 'regionList'.
 *
 * <p>Multi-AZ deployments: 1. There is at least one region specified which has a at least
 * 'replicationFactor' number of AZs.
 *
 * <p>2. There are multiple regions specified, and the sum total of all AZs in those regions is
 * greater than or equal to 'replicationFactor'. In this case, the preferred region can be specified
 * to hint which region needs to have a majority of the data copies if applicable, as well as
 * serving as the primary leader. Note that we do not currently support ability to place leaders in
 * a preferred region.
 *
 * <p>NOTE #1: The regions can potentially be present in different clouds.
 */
@Slf4j
@JsonIgnoreProperties(ignoreUnknown = true)
@JsonDeserialize(converter = UniverseDefinitionTaskParams.BaseConverter.class)
public class UniverseDefinitionTaskParams extends UniverseTaskParams {

  private static final Set<String> AWS_INSTANCE_WITH_EPHEMERAL_STORAGE_ONLY =
      ImmutableSet.of(
          "g5.", "g6.", "g6e.", "gr6.", "i3.", "i3en.", "i4g.", "i4i.", "im4gn.", "is4gen.", "p5.",
          "p5e.", "trn1.", "trn1n.", "x1.", "x1e.");

  public static final String UPDATING_TASK_UUID_FIELD = "updatingTaskUUID";
  public static final String PLACEMENT_MODIFICATION_TASK_UUID_FIELD =
      "placementModificationTaskUuid";
  public static final String IS_KUBERNETES_OPERATOR_CONTROLLED_FIELD =
      "isKubernetesOperatorControlled";

  public static final Set<SoftwareUpgradeState> IN_PROGRESS_UNIV_SOFTWARE_UPGRADE_STATES =
      ImmutableSet.of(
          SoftwareUpgradeState.Upgrading,
          SoftwareUpgradeState.RollingBack,
          SoftwareUpgradeState.Finalizing,
          SoftwareUpgradeState.Paused);

  @Constraints.Required()
  @Size(min = 1)
  public List<Cluster> clusters = new LinkedList<>();

  // This is set during configure to figure out which cluster type is intended to be modified.
  @ApiModelProperty public ClusterType currentClusterType;

  public ClusterType getCurrentClusterType() {
    return currentClusterType == null ? ClusterType.PRIMARY : currentClusterType;
  }

  // This should be a globally unique name - it is a combination of the customer id and the universe
  // id. This is used as the prefix of node names in the universe.
  @ApiModelProperty public String nodePrefix = null;

  // Runtime flags to be set when creating the Universe
  @JsonProperty(access = JsonProperty.Access.WRITE_ONLY)
  @ApiModelProperty
  public Map<String, String> runtimeFlags = null;

  // The UUID of the rootCA to be used to generate node certificates and facilitate TLS
  // communication between database nodes.
  @ApiModelProperty public UUID rootCA = null;

  // The UUID of the clientRootCA to be used to generate client certificates and facilitate TLS
  // communication between server and client.
  // This is made 'protected' to make sure there is no direct setting/getting
  @ApiModelProperty protected UUID clientRootCA = null;

  // This flag represents whether user has chosen to use same certificates for node to node and
  // client to server communication.
  // Default is set to true to ensure backward compatability
  @ApiModelProperty public boolean rootAndClientRootCASame = true;

  // This flag represents whether user has chosen to provide placement info
  // In Edit Universe if this flag is set we go through the NEW_CONFIG_FROM_PLACEMENT_INFO path
  @ApiModelProperty public boolean userAZSelected = false;

  // Set to true if resetting Universe form (in EDIT mode), false otherwise.
  @ApiModelProperty public boolean resetAZConfig = false;

  // TODO: Add a version number to prevent stale updates.
  // Set to true when an create/edit/destroy intent on the universe is started.
  @DeltaRetainLatest @ApiModelProperty public boolean updateInProgress = false;

  // Type of task which set updateInProgress flag.
  @DeltaRetainLatest @ApiModelProperty public TaskType updatingTask = null;

  // UUID of task which set updateInProgress flag.
  @DeltaRetainLatest @ApiModelProperty public UUID updatingTaskUUID = null;

  // This tracks that if latest operation on this universe has successfully completed. This flag is
  // reset each time a new operation on the universe starts, and is set at the very end of that
  // operation.
  @DeltaRetainLatest @ApiModelProperty public boolean updateSucceeded = true;

  // Set to true the first time a CreateUniverse task successfully finishes on this universe. Once
  // true it is never reset, so it distinguishes "universe was brought up at least once" from "the
  // most recent operation on this universe succeeded" (which is what updateSucceeded tracks).
  // Consumers such as HealthChecker and AlertConfigurationService use this to skip work for
  // universes that never made it past the initial creation task. Existing universes are backfilled
  // to true by a data migration.
  @ApiModelProperty public boolean creationSucceeded = false;

  // This tracks whether the universe is in the paused state or not.
  @ApiModelProperty public boolean universePaused = false;

  // UUID of last failed task that applied modification to cluster state.
  @DeltaRetainLatest @ApiModelProperty public UUID placementModificationTaskUuid = null;

  // Indicates whether automatic rollback was performed by the last update task.
  @ApiModelProperty public boolean autoRollbackPerformed = false;

  @ApiModelProperty public SoftwareUpgradeState softwareUpgradeState = SoftwareUpgradeState.Ready;

  @YbaApi(visibility = YbaApiVisibility.INTERNAL, sinceYBAVersion = "2025.2.0.0")
  @ApiModelProperty(value = "YbaApi Internal. FIPS compatibility is enabled for universe")
  public boolean fipsEnabled = false;

  // Set to true when software rollback is allowed.
  @ApiModelProperty(
      value = "Available since YBA version 2.20.2.0",
      accessMode = AccessMode.READ_ONLY)
  @YbaApi(visibility = YbaApiVisibility.PUBLIC, sinceYBAVersion = "2.20.2.0")
  public boolean isSoftwareRollbackAllowed = false;

  public enum SoftwareUpgradeState {
    @EnumValue("Ready")
    Ready,
    @EnumValue("Upgrading")
    Upgrading,
    @EnumValue("UpgradeFailed")
    UpgradeFailed,
    @EnumValue("PreFinalize")
    PreFinalize,
    @EnumValue("Paused")
    Paused,
    @EnumValue("Finalizing")
    Finalizing,
    @EnumValue("FinalizeFailed")
    FinalizeFailed,
    @EnumValue("RollingBack")
    RollingBack,
    @EnumValue("RollbackFailed")
    RollbackFailed
  }

  // The next cluster index to be used when a new read-only cluster is added.
  @ApiModelProperty public int nextClusterIndex = 1;

  // Flag to mark if the universe was created with insecure connections allowed.
  // Ideally should be false since we would never want to allow insecure connections,
  // but defaults to true since we want universes created through pre-TLS YW to be
  // unaffected.
  @ApiModelProperty public boolean allowInsecure = true;

  // Flag to check whether the txn_table_wait_ts_count gflag has to be set
  // while creating the universe or not. By default it should be false as we
  // should not set this flag for operations other than create universe.
  @ApiModelProperty public boolean setTxnTableWaitCountFlag = false;

  // Development flag to download package from s3 bucket.
  @ApiModelProperty public String itestS3PackagePath = "";

  @ApiModelProperty public String remotePackagePath = "";

  // EDIT mode: Set to true if nodes could be resized without full move.
  @ApiModelProperty public boolean nodesResizeAvailable = false;

  // This flag indicates whether the Kubernetes universe will use new
  // naming style of the Helm chart. The value cannot be changed once
  // set during universe creation. Default is set to false for
  // backward compatibility.
  @ApiModelProperty public boolean useNewHelmNamingStyle = false;

  @ApiModelProperty public UniverseSettings universeSettings = null;

  // Place all masters into default region flag.
  @YbaApi(visibility = YbaApiVisibility.DEPRECATED, sinceYBAVersion = "2025.2")
  @ApiModelProperty(
      value =
          "<b style=\"color:#ff0000\">Deprecated since YBA version 2025.2.</b> "
              + "With geo partitioning support, default region is replaced with default partition")
  @Deprecated
  public boolean mastersInDefaultRegion = true;

  // true iff created through a k8s CR and controlled by the
  // Kubernetes Operator.
  @ApiModelProperty public boolean isKubernetesOperatorControlled = false;

  @ApiModelProperty public Map<ClusterAZ, String> existingLBs = null;

  // Override the default DB present in pre-built Ami
  @ApiModelProperty(hidden = true)
  public boolean overridePrebuiltAmiDBVersion = false;

  // local value for sequence number
  @ApiModelProperty(hidden = true)
  @DeltaRetainLatest
  public int sequenceNumber = -1;

  // if we want to use a different SSH_USER instead of  what is defined in the accessKey
  // Use imagebundle to overwrite the sshPort
  @Nullable @ApiModelProperty @Deprecated public String sshUserOverride;

  @ApiModelProperty public Architecture arch;

  /** Allowed states for an imported universe. */
  public enum ImportedState {
    NONE, // Default, and for non-imported universes.
    STARTED,
    MASTERS_ADDED,
    TSERVERS_ADDED,
    IMPORTED
  }

  // State of the imported universe.
  @ApiModelProperty public ImportedState importedState = ImportedState.NONE;

  /** Type of operations that can be performed on the universe. */
  public enum Capability {
    READ_ONLY,
    EDITS_ALLOWED // Default, and for non-imported universes.
  }

  // Capability of the universe.
  @ApiModelProperty public Capability capability = Capability.EDITS_ALLOWED;

  /** Types of Clusters that can make up a universe. */
  public enum ClusterType {
    PRIMARY,
    ASYNC,
    ADDON
  }

  /** Allowed states for an exposing service of a universe */
  public enum ExposingServiceState {
    NONE, // Default, and means the universe was created before addition of the flag.
    EXPOSED,
    UNEXPOSED
  }

  /**
   * This are available update options when user clicks "Save" on EditUniverse page. UPDATE and
   * FULL_MOVE are handled by the same task (EditUniverse), the difference is that for FULL_MOVE ui
   * acts a little different. SMART_RESIZE_NON_RESTART - we don't need any confirmations for that as
   * it is non-restart. SMART_RESIZE - upgrade that handled by ResizeNode task GFLAGS_UPGRADE - for
   * the case of toggling "enable YSQL" and so on.
   */
  public enum UpdateOptions {
    UPDATE,
    FULL_MOVE,
    SMART_RESIZE_NON_RESTART,
    SMART_RESIZE,
    GFLAGS_UPGRADE
  }

  @ApiModelProperty public Set<UpdateOptions> updateOptions = new HashSet<>();

  @ApiModelProperty(hidden = true)
  @Getter
  @Setter
  private KubernetesResourceDetails kubernetesResourceDetails;

  @ApiModelProperty(value = "YbaApi Internal. OpenTelemetry Collector enabled for universe")
  @YbaApi(visibility = YbaApiVisibility.INTERNAL, sinceYBAVersion = "2.20.0.0")
  public boolean otelCollectorEnabled = false;

  @ApiModelProperty(
      hidden = true,
      value = "YbaApi Internal. Skip user intent match with task params")
  @YbaApi(visibility = YbaApiVisibility.INTERNAL, sinceYBAVersion = "2.23.0.0")
  public boolean skipMatchWithUserIntent = false;

  @ApiModelProperty(value = "YbaApi Internal. Install node agent in background if it is true")
  @YbaApi(visibility = YbaApiVisibility.INTERNAL, sinceYBAVersion = "2024.2.1.0")
  @DeltaRetainLatest
  public boolean installNodeAgent = false;

  @ApiModelProperty(value = "YbaApi Internal. True if a node agent for missing in any of the nodes")
  @YbaApi(visibility = YbaApiVisibility.INTERNAL, sinceYBAVersion = "2024.2.4.0")
  @DeltaRetainLatest
  public boolean nodeAgentMissing = false;

  @ApiModelProperty(value = "YbaApi Internal. State for additional services")
  @YbaApi(visibility = YbaApiVisibility.INTERNAL, sinceYBAVersion = "2025.1.0.0")
  public AdditionalServicesStateData additionalServicesStateData;

  // This tracks whether the universe is detached. This flag is set when a universe is detached, and
  // reset when it is attached to a YBA. The delete metadata API can only be called if this flag is
  // set.
  @ApiModelProperty(value = "YbaApi Internal. True if a universe has been detached")
  @YbaApi(visibility = YbaApiVisibility.INTERNAL, sinceYBAVersion = "2025.2.0.0")
  public boolean universeDetached = false;

  @Setter
  @Getter
  @ApiModelProperty(
      hidden = true,
      value = "YbaApi Internal. Information about capacity reservation.")
  @YbaApi(visibility = YbaApiVisibility.INTERNAL, sinceYBAVersion = "2.27.0.0")
  private CapacityReservationState capacityReservationState;

  // Subtasks record a load balancer before the cloud call, so a retry or a destroy sees load
  // balancers that a failed task created.
  @Setter
  @Getter
  @ApiModelProperty(
      hidden = true,
      value = "YbaApi Internal. Load balancers that YBA created or took over for this universe.")
  @YbaApi(visibility = YbaApiVisibility.INTERNAL, sinceYBAVersion = "2.31.0.0")
  private ManagedLoadBalancerState managedLoadBalancerState;

  @Setter
  @Getter
  @ApiModelProperty(value = "YbaApi Internal. PA Collector UUID")
  @YbaApi(visibility = YbaApiVisibility.INTERNAL, sinceYBAVersion = "2.29.0.0")
  @DeltaRetainLatest
  private UUID paCollectorUuid = null;

  /**
   * The Perf Advisor Endpoint this universe's collected data is forwarded to, set only for an
   * ONLINE registration. Kept here rather than read back from the collector so the sync loop can
   * work out what each collector needs without a round trip, and so an endpoint still in use cannot
   * be deleted while its collector is unreachable.
   */
  @Getter
  @Setter
  @ApiModelProperty(value = "YbaApi Internal. Perf Advisor Endpoint UUID")
  @YbaApi(visibility = YbaApiVisibility.INTERNAL, sinceYBAVersion = "2.29.0.0")
  @DeltaRetainLatest
  private UUID paEndpointUuid = null;

  /**
   * The Aeon integration this universe's collected data is forwarded to, set only for an ONLINE
   * registration, and never together with {@link #paEndpointUuid}. Kept here for the same reasons.
   */
  @Getter
  @Setter
  @ApiModelProperty(value = "YbaApi Internal. Aeon integration UUID", required = false)
  @YbaApi(visibility = YbaApiVisibility.INTERNAL, sinceYBAVersion = "2.33.0.0")
  @DeltaRetainLatest
  private UUID aeonIntegrationUuid = null;

  /**
   * How often the universe's nodes are scraped for its Aeon integration, as last written to their
   * collectors; null while no Aeon pipeline is on them. The integration's interval is what the
   * nodes should get. This is what they have, so it is what Perf Advisor's rate windows must use.
   */
  @Getter
  @Setter
  @ApiModelProperty(
      value = "YbaApi Internal. Perf Advisor metrics scrape interval, in seconds",
      required = false)
  @YbaApi(visibility = YbaApiVisibility.INTERNAL, sinceYBAVersion = "2.33.0.0")
  @DeltaRetainLatest
  private Integer paMetricsScrapeIntervalSec = null;

  /**
   * The id of the Aeon integration's ingest key last written to the universe's collectors, or null
   * while no Aeon pipeline is on them. The key itself is only on the integration. After a rotation,
   * a universe whose id differs from the integration's current key has its collectors rewritten,
   * and the old key is revoked only once no universe has it.
   */
  @Getter
  @Setter
  @ApiModelProperty(value = "YbaApi Internal. Aeon ingest key on the nodes", required = false)
  @YbaApi(visibility = YbaApiVisibility.INTERNAL, sinceYBAVersion = "2.33.0.0")
  @DeltaRetainLatest
  private UUID aeonIngestKeyId = null;

  @Data
  public static class UniverseSettings {
    @ApiModelProperty public boolean expertMode = false;
  }

  @Data
  public static class PerInstanceTypeReservation {
    private String instanceType;
    private Map<String, ZonedReservation> zonedReservation = new HashMap<>();
  }

  @Data
  public static class ZonedReservation {
    private String zone;
    private Set<String> vmNames = new HashSet<>();
    private String reservationName;
  }

  /** Per-zone reservations of the clouds that reserve by zone. */
  public interface ZoneReservation {
    String getZone();

    void setZone(String zone);

    String getRegion();

    void setRegion(String region);

    Map<String, PerInstanceTypeReservation> getReservationsByType();
  }

  @Data
  public static class AwsZoneReservation implements ZoneReservation {
    private UUID providerUUID;
    private String zone;
    private String region;
    private String reservationName;
    private Map<String, PerInstanceTypeReservation> reservationsByType = new HashMap<>();
  }

  @Data
  public static class GcpZoneReservation implements ZoneReservation {
    private UUID providerUUID;
    private String zone;
    private String region;
    private String reservationName;
    private Map<String, PerInstanceTypeReservation> reservationsByType = new HashMap<>();
  }

  @Data
  public static class AzureRegionReservation {
    private UUID providerUUID;
    private String groupName;
    private String region;
    private Set<String> zones = new HashSet<>();
    private Map<String, PerInstanceTypeReservation> reservationsByType = new HashMap<>();
  }

  public interface ReservationInfo {}

  @Data
  public static class AzureReservationInfo implements ReservationInfo {
    private Map<String, AzureRegionReservation> reservationsByRegionMap = new HashMap<>();
  }

  @Data
  public static class AwsReservationInfo implements ReservationInfo {
    private Map<String, AwsZoneReservation> reservationsByZoneMap = new HashMap<>();
  }

  @Data
  public static class GcpReservationInfo implements ReservationInfo {
    private Map<String, GcpZoneReservation> reservationsByZoneMap = new HashMap<>();
  }

  @Data
  public static class OciZoneReservation implements ZoneReservation {
    private String zone;
    private String region;
    private Map<String, PerInstanceTypeReservation> reservationsByType = new HashMap<>();
  }

  @Data
  public static class OciReservationInfo implements ReservationInfo {
    private Map<String, OciZoneReservation> reservationsByZoneMap = new HashMap<>();
  }

  @Data
  public static class CapacityReservationState {
    private Map<UUID, AzureReservationInfo> azureReservationInfos = new HashMap<>();
    private Map<UUID, AwsReservationInfo> awsReservationInfos = new HashMap<>();
    private Map<UUID, GcpReservationInfo> gcpReservationInfos = new HashMap<>();
    private Map<UUID, OciReservationInfo> ociReservationInfos = new HashMap<>();

    // other reservation types

    @JsonIgnore
    public boolean isEmpty() {
      return azureReservationInfos.isEmpty()
          && awsReservationInfos.isEmpty()
          && gcpReservationInfos.isEmpty()
          && ociReservationInfos.isEmpty();
    }
  }

  /** How far a K8s edit's master move got, in order. A retry reads it to pick master lists. */
  public enum MasterMoveStage {
    STARTED,
    // The masters the edit adds outside a master full move run, and may be in the Raft config.
    ADDED_MASTERS_RUNNING,
    // Those masters are in the Raft config. Recorded only before a master full move, which then
    // creates its pods.
    ADDED_MASTERS_JOINED,
    // The master full move's new masters run too, and may be in the Raft config.
    FULL_MOVE_MASTERS_RUNNING,
    OLD_MASTERS_REMOVED,
    // Every master step is over. From here tserver pods change, so a retry renders and pushes no
    // master list: one at the pre-edit pod counts would undo those changes.
    MASTERS_SETTLED
  }

  /** A wrapper for all the clusters that will make up the universe. */
  @JsonInclude(value = JsonInclude.Include.NON_NULL)
  @Slf4j
  public static class Cluster {

    public UUID uuid = UUID.randomUUID();

    @ApiModelProperty(required = false)
    public void setUuid(UUID uuid) {
      this.uuid = uuid;
    }

    // The type of this cluster.
    @Constraints.Required() public ClusterType clusterType;

    // The configuration for the universe the user intended.
    @Constraints.Required() public UserIntent userIntent;

    // The placement information computed from the user intent.
    @ApiModelProperty public PlacementInfo placementInfo = null;

    // The cluster index by which node names are sorted when shown in UI.
    // This is set internally by the placement util in the server, client should not set it.
    @ApiModelProperty public int index = 0;

    @ApiModelProperty(accessMode = AccessMode.READ_ONLY)
    @JsonProperty(access = JsonProperty.Access.READ_ONLY)
    public List<Region> regions;

    @Setter
    @Getter
    @ApiModelProperty(
        hidden = true,
        value = "YbaApi Internal. Kubernetes per AZ statefulset gflags checksum map")
    @YbaApi(visibility = YbaApiVisibility.INTERNAL, sinceYBAVersion = "2.23.0.0")
    private Map<UUID, Map<ServerType, String>> perAZServerTypeGflagsChecksumMap = new HashMap<>();

    @Setter
    @Getter
    @ApiModelProperty(
        hidden = true,
        value = "YbaApi Internal. Kubernetes statefulset cert checksum map")
    @YbaApi(visibility = YbaApiVisibility.INTERNAL, sinceYBAVersion = "2.27.0.0")
    private String certChecksum = null;

    @Setter
    @Getter
    @ApiModelProperty(
        hidden = true,
        value = "YbaApi Internal. Information about capacity reservation.")
    @YbaApi(visibility = YbaApiVisibility.INTERNAL, sinceYBAVersion = "2.27.0.0")
    private CapacityReservationState capacityReservationState;

    @Setter
    @Getter
    @ApiModelProperty(hidden = true, value = "YbaApi Internal. Saved pre-disk size")
    private Map<UUID, Map<ServerType, Integer>> originalDiskSize;

    // Current batch index for full move operations in Kubernetes universes.
    // Used for retryability to resume from the correct batch.
    @Setter
    @Getter
    @ApiModelProperty(hidden = true, value = "YbaApi Internal. Saved full move batch index for TS")
    private int currentTsFullMoveBatchIndex = -1;

    @Setter
    @Getter
    @ApiModelProperty(
        hidden = true,
        value = "YbaApi Internal. Saved full move batch index for Master")
    private int currentMasterFullMoveBatchIndex = -1;

    @Setter
    @Getter
    @ApiModelProperty(hidden = true, value = "YbaApi Internal. How far a K8s master move got")
    private MasterMoveStage masterMoveStage;

    @YbaApi(visibility = YbaApiVisibility.PREVIEW, sinceYBAVersion = "2.27.0.0")
    @Getter
    @Setter
    @ApiModelProperty(
        value = "List of current partitions. " + "WARNING: This is a preview API that could change")
    private List<PartitionInfo> partitions;

    @YbaApi(visibility = YbaApiVisibility.PREVIEW, sinceYBAVersion = "2.27.0.0")
    @Getter
    @Setter
    @ApiModelProperty(
        value =
            "Property indicating that tablespaces are created for partitions."
                + "WARNING: This is a preview API that could change")
    private boolean geoPartitioned;

    /** Default to PRIMARY. */
    private Cluster() {
      this(ClusterType.PRIMARY, new UserIntent());
    }

    /**
     * @param clusterType One of [PRIMARY, ASYNC]
     * @param userIntent Customized UserIntent describing the desired state of this Cluster.
     */
    public Cluster(ClusterType clusterType, UserIntent userIntent) {
      assert clusterType != null && userIntent != null;
      this.clusterType = clusterType;
      this.userIntent = userIntent;
    }

    @Override
    public int hashCode() {
      return new HashCodeBuilder(17, 37).append(uuid).toHashCode();
    }

    @Override
    public boolean equals(Object obj) {
      if (this == obj) {
        return true;
      }
      if (obj == null || obj.getClass() != getClass()) {
        return false;
      }
      Cluster other = (Cluster) obj;
      return uuid.equals(other.uuid);
    }

    public UUID getProviderUUIDForNode(NodeDetails node) {
      return getProviderUUIDByAZ(node.azUuid);
    }

    public UUID getProviderUUIDByAZ(UUID azUuid) {
      return searchProviderUUIDByAz(azUuid).orElseGet(() -> Util.getProviderByAz(azUuid).getUuid());
    }

    /**
     * Provider of a node whose AZ is not in this cluster's placement, looked up by the AZ. A stored
     * intent without provider specifications names one provider, but an edit that adds a provider
     * creates nodes in that provider's AZs before the intent is saved. Empty when the AZ is in the
     * placement, so the intent's single provider applies, or when the AZ cannot be found.
     */
    @JsonIgnore
    public Optional<Provider> getProviderOfNodeOutsidePlacement(NodeDetails nodeDetails) {
      if (nodeDetails == null
          || nodeDetails.azUuid == null
          || searchProviderUUIDByAz(nodeDetails.azUuid).isPresent()) {
        return Optional.empty();
      }
      return AvailabilityZone.maybeGet(nodeDetails.azUuid).map(AvailabilityZone::getProvider);
    }

    public CloudType getProviderCloudType(NodeDetails nodeDetails) {
      if (!userIntent.isMulticloudSupport()) {
        return getProviderOfNodeOutsidePlacement(nodeDetails)
            .map(Provider::getCloudCode)
            .orElse(userIntent.providerType);
      }
      Optional<ProviderSpecification> providerOpt =
          searchProviderUUIDByAz(nodeDetails.azUuid)
              .map(uuid -> userIntent.getProviderSpecification(uuid));
      if (!providerOpt.isPresent()) {
        return Util.getProviderByAz(nodeDetails.azUuid).getCloudCode();
      } else {
        return providerOpt.get().providerType;
      }
    }

    /**
     * Check if instance tags are same as the passed in cluster.
     *
     * @param cluster another cluster to check against.
     * @return true if the tag maps are same for aws provider, for each provider that supports
     *     modifying tags (aws, gcp and local currently).
     */
    public boolean areTagsSame(Cluster cluster) {
      if (cluster == null) {
        throw new IllegalArgumentException("Invalid cluster to compare.");
      }
      for (UUID providerUUID : userIntent.getAllProviderUUIDs()) {
        if (areTagsChanged(cluster, providerUUID)) {
          return false;
        }
      }
      return true;
    }

    /**
     * Check whether tags were changed for specific provider. If provider is not present in cluster
     * returning false. If provider doesn't support tags at all returning false.
     *
     * @param cluster
     * @param providerUUID
     * @return true if tags are not the same.
     */
    public boolean areTagsChanged(Cluster cluster, UUID providerUUID) {
      if (cluster == null) {
        throw new IllegalArgumentException("Invalid cluster to compare.");
      }
      if (!cluster.userIntent.getAllProviderUUIDs().contains(providerUUID)) {
        return false;
      }
      CloudType oldCloudType = cluster.userIntent.getProviderType(providerUUID);
      CloudType cloudType = userIntent.getProviderType(providerUUID);
      if (oldCloudType != cloudType) {
        throw new IllegalArgumentException(
            "Mismatched provider types, expected " + oldCloudType + " but got " + cloudType);
      }
      if (!Provider.InstanceTagsModificationEnabledProviders.contains(cloudType)) {
        return false;
      }
      return !Objects.equals(
          userIntent.getInstanceTagsForProvider(providerUUID),
          cluster.userIntent.getInstanceTagsForProvider(providerUUID));
    }

    private void validateDeviceInfo(
        CloudType cloudType,
        DeviceInfo deviceInfo,
        DeviceInfo masterDeviceInfo,
        Collection<NodeDetails> nodes) {
      checkDeviceInfo(deviceInfo, cloudType);
      if (masterDeviceInfo != null && userIntent.dedicatedNodes) {
        checkDeviceInfo(masterDeviceInfo, cloudType);
        checkStorageType(
            deviceInfo,
            cloudType,
            nodes.stream()
                .filter(n -> n.dedicatedTo == UniverseTaskBase.ServerType.TSERVER)
                .collect(Collectors.toSet()));
        checkStorageType(
            masterDeviceInfo,
            cloudType,
            nodes.stream()
                .filter(n -> n.dedicatedTo == UniverseTaskBase.ServerType.MASTER)
                .collect(Collectors.toSet()));
      } else {
        checkStorageType(deviceInfo, cloudType, nodes);
      }
    }

    /**
     * Checks the device info that the provider specs give to the zones of these nodes. Only for
     * clusters with provider specs.
     */
    public void validateProviderDeviceInfo(Collection<NodeDetails> nodes) {
      Map<UUID, List<NodeDetails>> byAzUUID =
          nodes.stream().collect(Collectors.groupingBy(NodeDetails::getAzUuid));
      byAzUUID.forEach(
          (azUUID, nds) -> {
            UUID providerUUID =
                searchProviderUUIDByAz(azUUID)
                    .orElseThrow(
                        () ->
                            new PlatformServiceException(
                                BAD_REQUEST,
                                "Zone " + azUUID + " has nodes but is not in the placement"));
            ProviderSpecification providerSpecification =
                userIntent.getProviderSpecification(providerUUID);
            if (providerSpecification == null) {
              throw new PlatformServiceException(
                  BAD_REQUEST, "No provider spec for provider " + providerUUID);
            }

            HierarchicalNodesSpec.NodeSpec tserverSpecification =
                providerSpecification
                    .calculateNodesSpecification(ServerType.TSERVER, azUUID)
                    .getNodeSpec();
            DeviceInfo masterDeviceInfo = null;
            if (userIntent.dedicatedNodes) {
              HierarchicalNodesSpec.NodeSpec masterSpecification =
                  providerSpecification
                      .calculateNodesSpecification(ServerType.MASTER, azUUID)
                      .getNodeSpec();
              if (masterSpecification.getDeviceInfo() != null
                  && !masterSpecification.getDeviceInfo().allNull()) {
                masterDeviceInfo = masterSpecification.getDeviceInfo();
              }
            }
            validateDeviceInfo(
                providerSpecification.providerType,
                tserverSpecification.getDeviceInfo(),
                masterDeviceInfo,
                nds);
          });
    }

    public void validate(
        boolean validateGFlagsConsistency,
        boolean isAuthEnforced,
        boolean isFipsEnabled,
        boolean useNodeToNodeClientCerts,
        Set<NodeDetails> nodes) {
      if (uuid == null) {
        throw new IllegalStateException("Cluster uuid should not be null");
      }
      if (placementInfo == null && CollectionUtils.isEmpty(partitions)) {
        throw new IllegalStateException("Placement should be provided");
      }
      if (!(userIntent.enableYSQL || userIntent.enableYCQL)) {
        throw new PlatformServiceException(
            BAD_REQUEST, "Enable at least one endpoint among YSQL and YCQL");
      }
      if (!userIntent.enableYSQL && userIntent.enableYSQLAuth) {
        throw new PlatformServiceException(
            BAD_REQUEST, "Cannot enable YSQL Authentication if YSQL endpoint is disabled.");
      }
      if (!userIntent.enableYCQL && userIntent.enableYCQLAuth) {
        throw new PlatformServiceException(
            BAD_REQUEST, "Cannot enable YCQL Authentication if YCQL endpoint is disabled.");
      }
      // Callers pass the universe node set. Storage, AZ, and proxy checks are per cluster.
      Set<NodeDetails> clusterNodes =
          CollectionUtils.isEmpty(nodes)
              ? Collections.emptySet()
              : nodes.stream().filter(n -> n.isInPlacement(uuid)).collect(Collectors.toSet());
      if (userIntent.isMulticloudSupport()) {
        // A provider without zones in the placement has no nodes yet, so its node settings are
        // optional until it is placed.
        PlacementInfo overallPlacement = getOverallPlacement();
        Set<UUID> placedProviders =
            overallPlacement == null
                ? Collections.emptySet()
                : overallPlacement
                    .azInfoStream()
                    .map(az -> az.cloud.uuid)
                    .collect(Collectors.toSet());
        for (ProviderSpecification spec : userIntent.providerSpecifications) {
          if (spec == null) {
            throw new PlatformServiceException(BAD_REQUEST, "Found null specification");
          }
          spec.validate(
              userIntent.dedicatedNodes, !placedProviders.contains(spec.getProviderUUID()));
        }
        validateProviderDeviceInfo(clusterNodes);
      } else if ((userIntent.masterDeviceInfo != null || userIntent.masterInstanceType != null)
          && !userIntent.dedicatedNodes) {
        throw new IllegalStateException(
            "masterDeviceInfo and masterInstanceType can only be set when dedicated nodes for "
                + "master and tserver are selected.");
      } else {
        validateDeviceInfo(
            userIntent.providerType,
            userIntent.deviceInfo,
            userIntent.masterDeviceInfo,
            clusterNodes);
      }
      validateAuth(isAuthEnforced);
      if (validateGFlagsConsistency) {
        GFlagsUtil.checkGflagsAndIntentConsistency(userIntent);
      }
      GFlagsUtil.validateGFlagValues(userIntent);
      GFlagsUtil.validateFipsCompliancy(userIntent, isFipsEnabled);
      GFlagsUtil.validateNodeToNodeClientCerts(userIntent, useNodeToNodeClientCerts);
      if (userIntent.specificGFlags != null) {
        if (clusterType == ClusterType.PRIMARY
            && userIntent.specificGFlags.isInheritFromPrimary()) {
          throw new IllegalStateException("Cannot inherit gflags for primary cluster");
        }
        userIntent.specificGFlags.validateConsistency();
      }
      validateProxyConfig(userIntent, clusterNodes);
    }

    public void validateProxyConfig(UserIntent userIntent, Collection<NodeDetails> nodeDetails) {
      if (CollectionUtils.isNotEmpty(nodeDetails)) {
        nodeDetails.stream()
            .map(nD -> nD.azUuid)
            .distinct()
            .forEach(
                azUUID -> {
                  ProxyConfig proxyConfig = userIntent.getProxyConfig(azUUID);
                  if (proxyConfig != null) {
                    proxyConfig.validate();
                  }
                });
      }
      if (userIntent.proxyConfig != null) {
        userIntent.proxyConfig.validate();
      }
    }

    /**
     * Validate to ensure that the user is not able to create a universe via API when they disable
     * YSQL Auth or YCQL Auth but yb.universe.auth.is_enforced runtime config value is true
     *
     * @param isAuthEnforced Runtime config value denoting if user is manadated to have auth.
     */
    private void validateAuth(boolean isAuthEnforced) {
      if (isAuthEnforced) {
        boolean enableYSQLAuth = userIntent.enableYSQLAuth;
        boolean enableYCQLAuth = userIntent.enableYCQLAuth;
        if ((userIntent.enableYSQL && !enableYSQLAuth)
            || (userIntent.enableYCQL && !enableYCQLAuth)) {
          throw new PlatformServiceException(
              BAD_REQUEST,
              "Global Policy mandates auth-enforced universes."
                  + "Make sure to enableAuth in request.");
        }
      }
    }

    private void checkDeviceInfo(DeviceInfo deviceInfo, CloudType cloudType) {
      if (cloudType.isRequiresDeviceInfo()) {
        if (deviceInfo == null) {
          throw new PlatformServiceException(
              BAD_REQUEST, "deviceInfo can't be empty for universe on " + cloudType + " provider");
        }
        if (cloudType == CloudType.onprem && StringUtils.isEmpty(deviceInfo.mountPoints)) {
          throw new PlatformServiceException(
              BAD_REQUEST, "Mount points are mandatory for onprem cluster");
        }
        deviceInfo.validate();
      }
    }

    private void checkStorageType(
        DeviceInfo deviceInfo, CloudType cloudType, Collection<NodeDetails> nodes) {
      if (deviceInfo == null) {
        return;
      }
      boolean hasEphemeralStorage =
          nodes.stream()
              .filter(n -> hasEphemeralStorage(cloudType, n.cloudInfo.instance_type, deviceInfo))
              .findFirst()
              .isPresent();
      if ((cloudType == CloudType.aws || cloudType == CloudType.oci) && hasEphemeralStorage) {
        // Local-disk AWS / OCI shapes should not have a remote storage type
        if (deviceInfo.storageType != null) {
          throw new PlatformServiceException(
              BAD_REQUEST,
              cloudType.name().toUpperCase()
                  + " instance with ephemeral storage can't have storageType set");
        }
      } else {
        if (cloudType.isRequiresStorageType() && deviceInfo.storageType == null) {
          throw new PlatformServiceException(
              BAD_REQUEST, "storageType can't be empty for universe on " + cloudType + " provider");
        }
      }
      PublicCloudConstants.StorageType storageType = deviceInfo.storageType;
      if (storageType != null) {
        if (storageType.getCloudType() != cloudType) {
          throw new PlatformServiceException(
              BAD_REQUEST,
              "Cloud type "
                  + cloudType.name()
                  + " is not compatible with storage type "
                  + storageType.name());
        }
      }
    }

    @JsonIgnore
    public PartitionInfo getDefaultPartition() {
      return partitions == null
          ? null
          : partitions.stream().filter(g -> g.defaultPartition).findFirst().get();
    }

    public Optional<UUID> searchProviderUUIDByAz(UUID azUUID) {
      if (!CollectionUtils.isEmpty(partitions)) {
        for (PartitionInfo partition : partitions) {
          Optional<UUID> ret = searchProviderUUIDByAz(azUUID, partition.getPlacement());
          if (ret.isPresent()) {
            return ret;
          }
        }
        return Optional.empty();
      }
      return searchProviderUUIDByAz(azUUID, getOverallPlacement());
    }

    public static Optional<UUID> searchProviderUUIDByAz(UUID azUUID, PlacementInfo placementInfo) {
      if (placementInfo == null) {
        return Optional.empty();
      }
      return placementInfo
          .azInfoStream()
          .filter(az -> az.placementAZ.uuid.equals(azUUID))
          .findFirst()
          .map(az -> az.cloud.uuid);
    }

    @JsonIgnore
    public Set<UUID> getAllRegionUUIDs() {
      PlacementInfo overallPlacement = getOverallPlacement();
      if (overallPlacement != null) {
        return overallPlacement
            .azInfoStream()
            .map(azInfo -> azInfo.region.uuid)
            .collect(Collectors.toCollection(LinkedHashSet::new)); // keep the order.
      }
      return Collections.emptySet();
    }

    @JsonIgnore
    public PlacementInfo getOverallPlacement() {
      if (!CollectionUtils.isEmpty(partitions)) {
        Collection<PlacementInfo> allPlacements = new ArrayList<>();
        Set<UUID> defaultPartitionAzs = new HashSet<>();
        for (PartitionInfo partition : partitions) {
          allPlacements.add(partition.placement);
          if (partition.defaultPartition && partition.placement != null) {
            defaultPartitionAzs.addAll(partition.placement.getAllAZUUIDs());
          }
        }
        PlacementInfo result = PlacementInfoUtil.mergePlacements(allPlacements);
        result
            .azStream()
            .forEach(
                az -> {
                  // AZs are disjoint across partitions.
                  if (!defaultPartitionAzs.contains(az.uuid)) {
                    // For non-default partition RF should be zero.
                    az.replicationFactor = 0;
                  }
                });
        return result;
      }
      return placementInfo;
    }
  }

  public static boolean hasEphemeralStorage(UniverseDefinitionTaskParams params) {
    if (CollectionUtils.isEmpty(params.nodeDetailsSet)) {
      return false;
    }
    Function<NodeDetails, Provider> providerGetter = Util.getProviderGetter(params);
    for (Cluster cluster : params.clusters) {
      for (NodeDetails node : params.nodeDetailsSet) {
        if (!node.isInPlacement(cluster.uuid)) {
          continue;
        }
        DeviceInfo deviceInfo = cluster.userIntent.evaluateDeviceInfoForNode(node);
        Provider provider = providerGetter.apply(node);
        CloudType providerType = provider.getCloudCode();
        if (hasEphemeralStorage(providerType, node.cloudInfo.instance_type, deviceInfo)) {
          return true;
        }
      }
    }
    return false;
  }

  public static boolean hasEphemeralStorage(
      CloudType providerType, String instanceType, DeviceInfo deviceInfo) {
    if (providerType == CloudType.aws && instanceType != null) {
      for (String prefix : AWS_INSTANCE_WITH_EPHEMERAL_STORAGE_ONLY) {
        if (instanceType.startsWith(prefix)) {
          return true;
        }
        String[] typeParts = instanceType.split("\\.");
        // AWS has a convention of using 'd' in the instance type for most local storage
        // instance types. Ideally, we can figure this out from the pricing data instead
        // so we don't have to hack this way.
        if (typeParts.length >= 1 && typeParts[0].contains("d")) {
          return true;
        }
      }
      return false;
    } else if (providerType == CloudType.gcp) {
      if (deviceInfo != null
          && deviceInfo.storageType == PublicCloudConstants.StorageType.Scratch) {
        return true;
      }
    } else if (providerType == CloudType.oci) {
      return instanceType != null
          && (instanceType.contains("DenseIO") || instanceType.contains("HPC"));
    }
    return false;
  }

  interface PerProcessOverrides<T> {
    Map<UniverseTaskBase.ServerType, T> getPerProcess();

    void setPerProcess(Map<UniverseTaskBase.ServerType, T> values);
  }

  @ApiModel(
      description =
          "WARNING: This is a preview API that could change."
              + " User intent Properties that can be overriden on per-process basis.")
  @Data
  public static class PerProcessDetails {
    @ApiModelProperty private String instanceType;
    @ApiModelProperty private DeviceInfo deviceInfo;

    public <T extends PerProcessDetails> void mergeWith(T other) {
      if (other == null) {
        return;
      }
      if (other.getDeviceInfo() != null && !other.getDeviceInfo().allNull()) {
        this.setDeviceInfo(other.getDeviceInfo());
      }
      if (other.getInstanceType() != null) {
        this.setInstanceType(other.getInstanceType());
      }
    }

    public <T, P extends PerProcessDetails> P mergeApply(T val, Function<T, P> extractor) {
      P result = null;
      if (val != null) {
        result = extractor.apply(val);
        if (result != null) {
          mergeWith(result);
        }
      }
      return result;
    }

    public boolean allNull() {
      return Stream.of(this.getDeviceInfo(), this.getInstanceType()).allMatch(Objects::isNull);
    }

    @JsonIgnore
    public void reset() {
      this.setDeviceInfo(null);
      this.setInstanceType(null);
    }
  }

  // TODO: We can migrate masterDeviceInfo, masterInstanceType here
  @ApiModel(
      description =
          "WARNING: This is a preview API that could change."
              + " User intent Properties that can be overriden")
  @Data
  public static class OverridenDetails extends PerProcessDetails {
    @ApiModelProperty private Integer cgroupSize;
    @ApiModelProperty private ProxyConfig proxyConfig;

    @Override
    public <T extends PerProcessDetails> void mergeWith(T other) {
      if (other == null) {
        return;
      }
      super.mergeWith(other);
      if (other instanceof OverridenDetails) {
        OverridenDetails oD = (OverridenDetails) other;
        if (oD.getCgroupSize() != null) {
          this.setCgroupSize(oD.getCgroupSize());
        }
        if (oD.getProxyConfig() != null) {
          this.setProxyConfig(oD.getProxyConfig());
        }
      }
    }
  }

  @ApiModel(
      description =
          "WARNING: This is a preview API that could change."
              + " Availability zone level overrides")
  @Data
  public static class AZOverrides extends OverridenDetails
      implements PerProcessOverrides<PerProcessDetails> {
    @ApiModelProperty private Map<UniverseTaskBase.ServerType, PerProcessDetails> perProcess;

    public boolean allNull() {
      return Stream.of(
              this.getCgroupSize(),
              this.getProxyConfig(),
              this.getPerProcess(),
              this.getDeviceInfo(),
              this.getInstanceType())
          .allMatch(Objects::isNull);
    }

    @JsonIgnore
    public void updatePerProcess(
        ServerType serverType, Consumer<PerProcessDetails> perProcessConsumer) {
      if (perProcess == null) {
        perProcess = new HashMap<>();
      }
      perProcess.compute(
          serverType,
          (k, v) -> {
            if (v == null) {
              v = new PerProcessDetails();
            }
            perProcessConsumer.accept(v);
            if (v != null && v.allNull()) {
              v = null;
            }
            return v;
          });
      if (perProcess.containsKey(serverType)
          && (perProcess.get(serverType) == null || perProcess.get(serverType).allNull())) {
        perProcess.remove(serverType);
      }
      if (MapUtils.isEmpty(perProcess)) {
        perProcess = null;
      }
    }

    @JsonIgnore
    public void reset() {
      this.setPerProcess(null);
      this.setCgroupSize(null);
      this.setProxyConfig(null);
      this.setDeviceInfo(null);
      this.setInstanceType(null);
    }
  }

  @ApiModel(
      description = "WARNING: This is a preview API that could change." + " User Intent overrides")
  @Data
  public static class UserIntentOverrides implements PerProcessOverrides<PerProcessDetails> {
    @ApiModelProperty private Map<UniverseTaskBase.ServerType, PerProcessDetails> perProcess;
    @ApiModelProperty private Map<UUID, AZOverrides> azOverrides;

    @JsonIgnore
    public UserIntentOverrides clone() {
      try {
        return Json.mapper()
            .treeToValue(Json.mapper().valueToTree(this), UserIntentOverrides.class);
      } catch (JsonProcessingException e) {
        throw new RuntimeException("Failed to clone overrides", e);
      }
    }

    @JsonIgnore
    private Map<UUID, ProxyConfig> getAZProxyConfigMap() {
      if (azOverrides != null) {
        return azOverrides.entrySet().stream()
            .filter(e -> e.getValue().getProxyConfig() != null)
            .collect(Collectors.toMap(e -> e.getKey(), e -> e.getValue().getProxyConfig()));
      }
      return null;
    }

    @JsonIgnore
    public void updateAZOverride(UUID azUUID, Consumer<AZOverrides> azOverridesConsumer) {
      if (azOverrides == null) {
        azOverrides = new HashMap<>();
      }
      azOverrides.compute(
          azUUID,
          (k, v) -> {
            if (v == null) {
              v = new AZOverrides();
            }
            azOverridesConsumer.accept(v);
            if (v != null && v.allNull()) {
              v = null;
            }
            return v;
          });
      if (azOverrides.containsKey(azUUID)
          && (azOverrides.get(azUUID) == null || azOverrides.get(azUUID).allNull())) {
        azOverrides.remove(azUUID);
      }
      if (MapUtils.isEmpty(azOverrides)) {
        azOverrides = null;
      }
    }

    @JsonIgnore
    public void unsetCgroupSize() {
      Consumer<AZOverrides> azOverridesConsumer = azO -> azO.setCgroupSize(null);
      if (MapUtils.isNotEmpty(azOverrides)) {
        Set<UUID> azUUIDs = new HashSet<UUID>(azOverrides.keySet());
        azUUIDs.stream().forEach(azUUID -> updateAZOverride(azUUID, azOverridesConsumer));
      }
    }

    @JsonIgnore
    public void removeNonRequiredAZs(Set<UUID> usedAZs) {
      if (MapUtils.isEmpty(azOverrides)) {
        return;
      }
      azOverrides.keySet().retainAll(usedAZs);
    }

    @JsonIgnore
    public boolean allNull() {
      return Stream.of(this.getAzOverrides(), this.getPerProcess()).allMatch(Objects::isNull);
    }
  }

  @ApiModel(
      description =
          "WARNING: This is a preview API that could change." + " Information about Geo partition")
  @Data
  public static class PartitionInfo {
    @ApiModelProperty UUID uuid = UUID.randomUUID();
    @Constraints.Required() @ApiModelProperty private String name;
    @ApiModelProperty private boolean defaultPartition;
    @ApiModelProperty private PlacementInfo placement;
    @ApiModelProperty private int replicationFactor;
    @ApiModelProperty private String tablespaceName;
  }

  @Data
  @JsonIgnoreProperties({"enableLoadBalancer", "exposingServiceState"})
  public static class K8sProviderSpecification {
    @ApiModelProperty protected String helmOverrides;
    @ApiModelProperty protected Map<String, String> azHelmOverrides;
  }

  @Data
  public static class ProviderSpecification extends K8sProviderSpecification {
    @ApiModelProperty @NotNull private UUID providerUUID;
    @ApiModelProperty @NotNull private CloudType providerType;
    @ApiModelProperty private String accessKeyCode;
    @ApiModelProperty private String awsInstanceProfile;
    @ApiModelProperty private UUID imageBundleUUID;
    @ApiModelProperty private Map<String, String> instanceTags = new HashMap<>();
    @ApiModelProperty @NotNull private HierarchicalNodesSpec.RootNodesSpec nodesSpecs;

    @JsonIgnore
    public ProviderSpecification clone() {
      JsonNode details = Json.toJson(this);
      return Json.fromJson(details, ProviderSpecification.class);
    }

    @JsonIgnore
    public HierarchicalNodesSpec.NodeSpecInfo calculateNodesSpecification(
        ServerType serverType, UUID azUUID) {
      return HierarchicalNodesSpec.getSpecification(nodesSpecs, serverType, azUUID);
    }

    /**
     * Merges nodes specifications over hierarchy (for each hierarchy node). If source or target
     * doesn't have node in hierarchy, but the opposite has - we will create empty node.
     *
     * @param spec provider specification
     * @param merger merging logic
     */
    public void mergeNodesSpecification(
        ProviderSpecification spec, Consumer<HierarchicalNodesSpec.NodesSpecsMergeItem> merger) {
      HierarchicalNodesSpec.merge(nodesSpecs, spec.nodesSpecs, merger);
    }

    /**
     * Validates all the required fields for ProviderSpecification.
     *
     * @param isDedicated Whether it is dedicated masters mode.
     * @param isPartialUpdate Whether that state would be used to partially update basic state.
     */
    public void validate(boolean isDedicated, boolean isPartialUpdate) {
      if (providerUUID == null) {
        throw new PlatformServiceException(BAD_REQUEST, "providerUUID must be set");
      }
      if (providerType == null) {
        throw new PlatformServiceException(BAD_REQUEST, "providerType must be set");
      }
      if (nodesSpecs == null) {
        throw new PlatformServiceException(BAD_REQUEST, "nodesSpecs must be set");
      }
      HierarchicalNodesSpec.NodeSpec tserverSpecification = nodesSpecs.getTserverSpecification();
      HierarchicalNodesSpec.NodeSpec masterSpecification = nodesSpecs.getMasterSpecification();

      if (!isPartialUpdate) {
        if (tserverSpecification == null) {
          throw new PlatformServiceException(
              BAD_REQUEST, "nodesSpecs.tserverSpecification must be set");
        }
        if (tserverSpecification.getInstanceType() == null) {
          throw new PlatformServiceException(BAD_REQUEST, "Specify base instance type for tserver");
        }
        if (tserverSpecification.getDeviceInfo() == null) {
          throw new PlatformServiceException(BAD_REQUEST, "Specify base device info for tserver");
        }
        if (isDedicated) {
          if (masterSpecification == null) {
            throw new PlatformServiceException(
                BAD_REQUEST,
                "nodesSpecs.masterSpecification must be set for dedicated masters mode");
          }
          if (masterSpecification.getInstanceType() == null) {
            throw new PlatformServiceException(
                BAD_REQUEST, "Specify base instance type for master");
          }
          if (masterSpecification.getDeviceInfo() == null) {
            throw new PlatformServiceException(BAD_REQUEST, "Specify base device info for master");
          }
        }
      }

      if (!isDedicated) {
        if (masterSpecification != null && !masterSpecification.isEmpty()) {
          throw new PlatformServiceException(
              BAD_REQUEST,
              "nodesSpecs.masterSpecification cannot be set for non-dedicated masters mode");
        }
      }
      nodesSpecs.validate();
      if (!isDedicated && nodesSpecs.hasMasterOverrides()) {
        throw new PlatformServiceException(
            BAD_REQUEST,
            "nodesSpecs.regionNodesSpecs cannot have a masterSpecification for non-dedicated"
                + " masters mode");
      }
    }
  }

  /** The user defined intent for the universe. */
  @Slf4j
  public static class UserIntent {

    // Nice name for the universe.
    @Constraints.Required() @ApiModelProperty public String universeName;

    // TODO: https://github.com/yugabyte/yugabyte-db/issues/8190
    // The cloud provider UUID.
    @ApiModelProperty public String provider;

    // The cloud provider type as an enum. This is set in the middleware from the provider UUID
    // field above.
    @ApiModelProperty public CloudType providerType = CloudType.unknown;

    @ApiModelProperty public List<ProviderSpecification> providerSpecifications;

    // The replication factor.
    @Constraints.Min(1)
    @ApiModelProperty
    public int replicationFactor = 3;

    // The list of regions that the user wants to place data replicas into.
    @ApiModelProperty public List<UUID> regionList;

    // The regions that the user wants to nominate as the preferred region. This makes sense only
    // for a multi-region setup.
    @ApiModelProperty public UUID preferredRegion;

    // Cloud Instance Type that the user wants for tserver nodes.
    @Constraints.Required()
    @ApiModelProperty(
        value =
            "Instance type that is used for tserver nodes "
                + "in current cluster. Could be modified in payload for /resize_node API call")
    public String instanceType;

    // Used only for k8s universes when instance type is set to custom.
    @ApiModelProperty public K8SNodeResourceSpec masterK8SNodeResourceSpec;

    @ApiModelProperty public K8SNodeResourceSpec tserverK8SNodeResourceSpec;

    @Data
    public static class K8SNodeResourceSpec {
      // Memory in GiB
      public Double memoryGib = 4.0;
      // CPU in core count
      public Double cpuCoreCount = 2.0;

      public K8SNodeResourceSpec clone() {
        K8SNodeResourceSpec spec = new K8SNodeResourceSpec();
        spec.memoryGib = memoryGib;
        spec.cpuCoreCount = cpuCoreCount;
        return spec;
      }
    }

    public static final double MIN_CPU = 0.5;
    public static final double MAX_CPU = 100.0;
    public static final double MIN_MEMORY = 2.0;
    public static final double MAX_MEMORY = 1000.0;

    // The number of nodes to provision. These include ones for both masters and tservers.
    @Constraints.Min(1)
    @ApiModelProperty
    public int numNodes;

    // Universe level overrides for kubernetes universes.
    @ApiModelProperty public String universeOverrides;

    // AZ level overrides for kubernetes universes.
    @ApiModelProperty public Map<String, String> azOverrides;

    // The software version of YB to install.
    @Constraints.Required() @ApiModelProperty public String ybSoftwareVersion;

    @Constraints.Required() @ApiModelProperty public String accessKeyCode;

    @ApiModelProperty("Device specification that is used for tserver nodes " + "in current cluster")
    public DeviceInfo deviceInfo;

    @ApiModelProperty(notes = "default: true")
    public boolean assignPublicIP = true;

    @ApiModelProperty(value = "Whether to assign static public IP")
    public boolean assignStaticPublicIP = false;

    @ApiModelProperty(notes = "default: false")
    public boolean useSpotInstance = false;

    @ApiModelProperty(notes = "Max price we are willing to pay for spot instance")
    public Double spotPrice = 0.0;

    @ApiModelProperty() public boolean useTimeSync = false;

    @ApiModelProperty() public boolean enableYCQL = true;

    @ApiModelProperty() public String ysqlPassword;

    @ApiModelProperty() public String ycqlPassword;

    @ApiModelProperty(hidden = true)
    public boolean defaultYsqlPassword = false;

    @ApiModelProperty(hidden = true)
    public boolean defaultYcqlPassword = false;

    @ApiModelProperty() public Long kubernetesOperatorVersion;

    @ApiModelProperty() public boolean enableYSQLAuth = false;

    @ApiModelProperty() public boolean enableYCQLAuth = false;

    @ApiModelProperty() public boolean enableYSQL = true;

    @ApiModelProperty() public boolean enableConnectionPooling = false;

    @ApiModelProperty(notes = "default: false")
    public boolean enableYEDIS = false;

    @ApiModelProperty() public boolean enableNodeToNodeEncrypt = false;

    @ApiModelProperty() public boolean enableClientToNodeEncrypt = false;

    @ApiModelProperty(
        value =
            "WARNING: This is a preview API that could change. Servers require a client cert on"
                + " RPC (node_to_node_encryption_use_client_certificates). Supported only on"
                + " Kubernetes universes whose node-to-node encryption uses a cert-manager"
                + " (K8SCertManager) root CA; VM universes and Kubernetes universes with other root"
                + " CA types are not supported. Can only be set at universe creation.")
    @YbaApi(visibility = YbaApiVisibility.PREVIEW, sinceYBAVersion = "2026.2.0.0")
    public boolean useNodeToNodeClientCerts = false;

    @Deprecated
    @YbaApi(visibility = YbaApiVisibility.DEPRECATED, sinceYBAVersion = "2025.1")
    @ApiModelProperty(
        value =
            "<b style=\"color:#ff0000\">Deprecated since YBA version 2025.1.</b> "
                + "Use userIntent.deviceInfo.cloudVolumeEncryption instead")
    public boolean enableVolumeEncryption = false;

    @ApiModelProperty() public boolean enableIPV6 = false;

    @ApiModelProperty() public UUID imageBundleUUID;

    // Flag to use if we need to deploy a loadbalancer/some kind of
    // exposing service for the cluster.
    // Defaults to NONE since that was the behavior before.
    // NONE for k8s means it was enabled, NONE for VMs means disabled.
    // Can eventually be used when we create loadbalancer services for
    // our cluster deployments.
    // Setting at user intent level since it can be unique across types of clusters.
    @ApiModelProperty(notes = "default: NONE")
    public ExposingServiceState enableExposingService = ExposingServiceState.NONE;

    @ApiModelProperty(
        hidden = true,
        value = "YbaApi Internal. Default service scope for Kubernetes universes")
    @YbaApi(visibility = YbaApiVisibility.INTERNAL, sinceYBAVersion = "2.23.0.0")
    public boolean defaultServiceScopeAZ = true;

    @ApiModelProperty public String awsArnString;
    @ApiModelProperty() public boolean enableLB = false;

    // When this is set to true, YW will setup the universe to communicate by way of hostnames
    // instead of ip addresses. These hostnames will have been provided during on-prem provider
    // setup and will be in-place of privateIP
    @Deprecated @ApiModelProperty() public boolean useHostname = false;

    @ApiModelProperty() public Boolean useSystemd = true;

    // Info of all the gflags that the user would like to save to the universe. These will be
    // used during edit universe, for example, to set the flags on new nodes to match
    // existing nodes' settings.
    @YbaApi(visibility = YbaApiVisibility.DEPRECATED, sinceYBAVersion = "2.18.6.0")
    @Deprecated
    @ApiModelProperty(
        "User-defined gflags for master. <b style=\"color:#ff0000\">Deprecated since YBA version"
            + " 2.18.6.0.</b> Use specificGFlags")
    public Map<String, String> masterGFlags = new HashMap<>();

    @YbaApi(visibility = YbaApiVisibility.DEPRECATED, sinceYBAVersion = "2.18.6.0")
    @Deprecated
    @ApiModelProperty(
        "User-defined gflags for tserver. <b style=\"color:#ff0000\">Deprecated since YBA version"
            + " 2.18.6.0.</b> Use specificGFlags")
    public Map<String, String> tserverGFlags = new HashMap<>();

    // Flags for YB-Controller.
    @DeltaRetainLatest @ApiModelProperty public Map<String, String> ybcFlags = new HashMap<>();

    // Instance tags
    @ApiModelProperty public Map<String, String> instanceTags = new HashMap<>();

    // True if user wants to have dedicated nodes for master and tserver processes.
    @ApiModelProperty public boolean dedicatedNodes = false;

    // Instance type used for dedicated master nodes.
    @Nullable
    @ApiModelProperty(
        "Instance type that is used for master nodes in current cluster "
            + "(in dedicated masters mode). "
            + "Could be modified in payload for /resize_node API call")
    public String masterInstanceType;

    // Device info for dedicated master nodes.
    @Nullable
    @ApiModelProperty(
        "Device specification that is used for master nodes "
            + "in current cluster (in dedicated masters mode)")
    public DeviceInfo masterDeviceInfo;

    // New version of gflags. If present - replaces old masterGFlags/tserverGFlags thing
    @ApiModelProperty("User-defined gflags for all processes.")
    public SpecificGFlags specificGFlags;

    // Overrides for some of user intent values per AZ or/and process type.
    @YbaApi(visibility = YbaApiVisibility.PREVIEW, sinceYBAVersion = "2.20.3.0")
    @Getter
    @Setter
    @ApiModelProperty(
        value =
            "WARNING: This is a preview API that could change. User Intent/Availability zone level"
                + " overrides")
    private UserIntentOverrides userIntentOverrides;

    // Amount of memory to limit the postgres process to via the ysql cgroup (in megabytes)
    // 0 will not set any cgroup limits.
    // For read replica null or -1 value means use that of from primary cluster.
    @Getter @Setter @ApiModelProperty private Integer cgroupSize;

    // Audit Logging Config
    @ApiModelProperty(value = "YbaApi Internal. Audit Logging configuration")
    @YbaApi(visibility = YbaApiVisibility.INTERNAL, sinceYBAVersion = "2.20.0.0")
    public AuditLogConfig auditLogConfig;

    public AuditLogConfig getAuditLogConfig() {
      return auditLogConfig;
    }

    // Query Logging Config
    @ApiModelProperty(value = "YbaApi Internal. Query Logging configuration")
    @YbaApi(visibility = YbaApiVisibility.INTERNAL, sinceYBAVersion = "2025.2.0.0")
    public QueryLogConfig queryLogConfig;

    public QueryLogConfig getQueryLogConfig() {
      return queryLogConfig;
    }

    // Metrics Export Config
    @ApiModelProperty(value = "YbaApi Internal. Metrics Export configuration")
    @YbaApi(visibility = YbaApiVisibility.INTERNAL, sinceYBAVersion = "2025.2.0.0")
    public MetricsExportConfig metricsExportConfig;

    public MetricsExportConfig getMetricsExportConfig() {
      return metricsExportConfig;
    }

    // Proxy config HTTP_RPOXY, HTTPS_PROXY, NO_PROXY
    @YbaApi(visibility = YbaApiVisibility.PREVIEW, sinceYBAVersion = "2.20.3.0")
    @Getter
    @Setter
    @ApiModelProperty(
        value =
            "WARNING: This is a preview API that could change. Universe's Proxy Config for DB"
                + " nodes")
    private ProxyConfig proxyConfig;

    @YbaApi(visibility = YbaApiVisibility.INTERNAL, sinceYBAVersion = "2.25.1.0")
    @Getter
    @Setter
    @ApiModelProperty(value = "YbaApi Internal. Use clockbound as time source")
    private boolean useClockbound = false;

    @Data
    @ApiModel(description = "Multi-tenancy configuration for QoS")
    public static class MultiTenancyConfig {
      @ApiModelProperty(value = "Enable QoS-based multi-tenancy (sets enable_qos gflag)")
      private boolean enableQos = false;

      @ApiModelProperty(value = "Maximum per-database CPU percentage")
      @Nullable
      private Double qosMaxDbCpuPercent;

      @ApiModelProperty(value = "Maximum number of databases allowed")
      @Nullable
      private Integer qosMaxDbCount;

      @Override
      public MultiTenancyConfig clone() {
        MultiTenancyConfig newConfig = new MultiTenancyConfig();
        newConfig.enableQos = enableQos;
        newConfig.qosMaxDbCount = qosMaxDbCount;
        newConfig.qosMaxDbCpuPercent = qosMaxDbCpuPercent;
        return newConfig;
      }

      @Override
      public boolean equals(Object other) {
        if (other == null) {
          return false;
        }
        if (other.getClass() != this.getClass()) {
          return false;
        }
        MultiTenancyConfig otherMt = (MultiTenancyConfig) other;
        return enableQos == otherMt.enableQos
            && Objects.equals(qosMaxDbCount, otherMt.getQosMaxDbCount())
            && Objects.equals(qosMaxDbCpuPercent, otherMt.getQosMaxDbCpuPercent());
      }
    }

    @YbaApi(visibility = YbaApiVisibility.PREVIEW, sinceYBAVersion = "2026.1.0.0")
    @Getter
    @Setter
    @Nullable
    @ApiModelProperty(
        value = "WARNING: This is a preview API that could change. Multi-tenancy configuration")
    private MultiTenancyConfig multiTenancy;

    @Data
    @ApiModel(description = "Load balancers that YBA creates and manages for a cluster")
    public static class ManagedLoadBalancerConfig {
      @ApiModelProperty(value = "Create a private L4 load balancer in each region of the cluster")
      private boolean enablePrivate = false;

      @ApiModelProperty(
          value =
              "Create a public L4 load balancer in each region of the cluster. Not supported yet."
                  + " Must be false.")
      private boolean enablePublic = false;

      @ApiModelProperty(
          value =
              "DNS names that clients use to reach the load balancers, for example"
                  + " db.example.com or *.db.example.com. YBA adds them, and the load balancer"
                  + " address, to the server certs that its self-signed CA signs for the nodes"
                  + " behind the load balancers. IP addresses are rejected. In an edit, leaving"
                  + " this out keeps the current names, and an empty list clears them. To"
                  + " change the names, the setting must also set enablePrivate to true.")
      @Nullable
      private List<String> dnsNames;

      @Override
      public ManagedLoadBalancerConfig clone() {
        ManagedLoadBalancerConfig newConfig = new ManagedLoadBalancerConfig();
        newConfig.enablePrivate = enablePrivate;
        newConfig.enablePublic = enablePublic;
        newConfig.dnsNames = dnsNames == null ? null : new ArrayList<>(dnsNames);
        return newConfig;
      }
    }

    @YbaApi(visibility = YbaApiVisibility.PREVIEW, sinceYBAVersion = "2.31.0.0")
    @Getter
    @Setter
    @Nullable
    @ApiModelProperty(
        value =
            "WARNING: This is a preview API that could change. Load balancers that YBA creates,"
                + " manages and deletes. Set when the universe is created. An edit can turn it on"
                + " or off. When it turns it on, YBA takes over the load balancer that the zones of"
                + " a region name with lbName. At create, it must enable at least one load"
                + " balancer; in an edit, one that enables none turns it off and leaving it out"
                + " keeps it.")
    private ManagedLoadBalancerConfig managedLoadBalancer;

    @ApiModelProperty(
        hidden = true,
        value = "YbaApi Internal. Universe provisioned with cpu cgroup")
    @Getter
    @Setter
    private boolean cpuCgroupConfigured;

    // Source of truth for whether every node in this universe has cross-cloud federated IAM set up.
    // Set only after the per-node fan-out succeeds on all nodes, so add-node/edit can key off it,
    // never leaving the universe in a mixed (some-federated) state.
    @ApiModelProperty(
        hidden = true,
        value = "YbaApi Internal. All nodes configured for cross-cloud federated IAM")
    @Getter
    @Setter
    private boolean federationConfigured;

    @Getter
    @Setter
    @Nullable
    @ApiModelProperty(hidden = true, value = "YbaApi Internal. OSS universe migration config")
    private UniverseMigrationConfig migrationConfig;

    @YbaApi(visibility = YbaApiVisibility.PREVIEW, sinceYBAVersion = "2025.2.0.0")
    @Getter
    @Setter
    @ApiModelProperty(
        value =
            "WARNING: This is a preview API that could change. Use YBDB inbuilt YBC for K8s"
                + " universe")
    private boolean useYbdbInbuiltYbc = false;

    @JsonIgnore
    public boolean isQosEnabled() {
      return multiTenancy != null && multiTenancy.isEnableQos();
    }

    @JsonIgnore
    public boolean isManagedLoadBalancerEnabled() {
      return managedLoadBalancer != null
          && (managedLoadBalancer.isEnablePrivate() || managedLoadBalancer.isEnablePublic());
    }

    @Override
    public String toString() {
      StringBuilder sb = new StringBuilder();
      sb.append("UserIntent for universe=").append(universeName);
      sb.append(", type=").append(instanceType);
      sb.append(", spotInstance=").append(useSpotInstance);
      sb.append(", useSpotInstance=").append(useSpotInstance);
      sb.append(", spotPrice=").append(spotPrice);
      sb.append(", useSpotInstance=").append(useSpotInstance);
      sb.append(", numNodes=").append(numNodes);
      sb.append(", prov=").append(provider);
      sb.append(", provType=").append(providerType);
      sb.append(", RF=").append(replicationFactor);
      sb.append(", regions=").append(regionList);
      sb.append(", pref=").append(preferredRegion);
      sb.append(", ybVersion=").append(ybSoftwareVersion);
      sb.append(", accessKey=").append(accessKeyCode);
      sb.append(", deviceInfo=").append(deviceInfo);
      sb.append(", timeSync=").append(useTimeSync);
      sb.append(", publicIP=").append(assignPublicIP);
      sb.append(", staticPublicIP=").append(assignStaticPublicIP);
      sb.append(", tags=").append(instanceTags);
      sb.append(", masterInstanceType=").append(masterInstanceType);
      sb.append(", imageBundleUUID=").append(imageBundleUUID);
      sb.append(", kubernetesOperatorVersion=").append(kubernetesOperatorVersion);
      sb.append(", providerSpecifications=").append(providerSpecifications);
      return sb.toString();
    }

    @Override
    public UserIntent clone() {
      UserIntent newUserIntent = new UserIntent();
      newUserIntent.universeName = universeName;
      newUserIntent.provider = provider;
      newUserIntent.providerType = providerType;
      newUserIntent.replicationFactor = replicationFactor;
      if (regionList != null) {
        newUserIntent.regionList = new ArrayList<>(regionList);
      }
      newUserIntent.preferredRegion = preferredRegion;
      newUserIntent.instanceType = instanceType;
      newUserIntent.numNodes = numNodes;
      newUserIntent.ybSoftwareVersion = ybSoftwareVersion;
      newUserIntent.useSystemd = useSystemd;
      newUserIntent.accessKeyCode = accessKeyCode;
      newUserIntent.assignPublicIP = assignPublicIP;
      newUserIntent.useSpotInstance = useSpotInstance;
      newUserIntent.spotPrice = spotPrice;
      newUserIntent.assignStaticPublicIP = assignStaticPublicIP;
      newUserIntent.specificGFlags = specificGFlags == null ? null : specificGFlags.clone();
      newUserIntent.masterGFlags = new HashMap<>(masterGFlags);
      newUserIntent.tserverGFlags = new HashMap<>(tserverGFlags);
      newUserIntent.useTimeSync = useTimeSync;
      newUserIntent.enableYSQL = enableYSQL;
      newUserIntent.enableConnectionPooling = enableConnectionPooling;
      newUserIntent.enableYCQL = enableYCQL;
      newUserIntent.enableYSQLAuth = enableYSQLAuth;
      newUserIntent.enableYCQLAuth = enableYCQLAuth;
      newUserIntent.ysqlPassword = ysqlPassword;
      newUserIntent.ycqlPassword = ycqlPassword;
      newUserIntent.enableYEDIS = enableYEDIS;
      newUserIntent.enableNodeToNodeEncrypt = enableNodeToNodeEncrypt;
      newUserIntent.enableClientToNodeEncrypt = enableClientToNodeEncrypt;
      newUserIntent.useNodeToNodeClientCerts = useNodeToNodeClientCerts;
      newUserIntent.instanceTags = new HashMap<>(instanceTags);
      newUserIntent.enableLB = enableLB;
      if (deviceInfo != null) {
        newUserIntent.deviceInfo = deviceInfo.clone();
      }
      newUserIntent.masterInstanceType = masterInstanceType;
      if (masterDeviceInfo != null) {
        newUserIntent.masterDeviceInfo = masterDeviceInfo.clone();
      }
      newUserIntent.dedicatedNodes = dedicatedNodes;
      if (userIntentOverrides != null) {
        newUserIntent.userIntentOverrides = userIntentOverrides.clone();
      }
      newUserIntent.cgroupSize = cgroupSize;
      if (proxyConfig != null) {
        newUserIntent.proxyConfig = proxyConfig.clone();
      }
      if (masterK8SNodeResourceSpec != null) {
        newUserIntent.masterK8SNodeResourceSpec = masterK8SNodeResourceSpec.clone();
      }
      if (tserverK8SNodeResourceSpec != null) {
        newUserIntent.tserverK8SNodeResourceSpec = tserverK8SNodeResourceSpec.clone();
      }
      newUserIntent.useClockbound = useClockbound;
      if (multiTenancy != null) {
        newUserIntent.multiTenancy = multiTenancy.clone();
      }
      if (managedLoadBalancer != null) {
        newUserIntent.managedLoadBalancer = managedLoadBalancer.clone();
      }
      newUserIntent.useYbdbInbuiltYbc = useYbdbInbuiltYbc;
      newUserIntent.federationConfigured = federationConfigured;
      if (!CollectionUtils.isEmpty(providerSpecifications)) {
        newUserIntent.providerSpecifications = new ArrayList<>();
        for (ProviderSpecification providerSpecification : providerSpecifications) {
          newUserIntent.providerSpecifications.add(providerSpecification.clone());
        }
      }
      return newUserIntent;
    }

    @JsonIgnore
    public boolean isMulticloudSupport() {
      return !CollectionUtils.isEmpty(providerSpecifications);
    }

    /**
     * Drops the master settings of the provider specs. {@link ProviderSpecification#validate}
     * rejects them on a non-dedicated cluster, and leftover ones would apply again if dedicated
     * mode is turned back on.
     */
    public void clearProviderMasterSpecifications() {
      if (!isMulticloudSupport()) {
        return;
      }
      for (ProviderSpecification spec : providerSpecifications) {
        if (spec.getNodesSpecs() != null) {
          spec.getNodesSpecs().clearMasterSpecifications();
        }
      }
    }

    public ProviderSpecification getProviderSpecification(UUID providerUUID) {
      if (providerSpecifications == null) {
        throw new IllegalStateException("Provider specifications is null");
      }
      return providerSpecifications.stream()
          .filter(p -> p.providerUUID.equals(providerUUID))
          .findFirst()
          .orElse(null);
    }

    public ProviderSpecification getOrCreateProviderSpecification(UUID providerUUID) {
      if (providerSpecifications == null) {
        providerSpecifications = new ArrayList<>();
      }
      ProviderSpecification providerSpecification = getProviderSpecification(providerUUID);
      if (providerSpecification == null) {
        providerSpecification = new ProviderSpecification();
        providerSpecification.setProviderUUID(providerUUID);
        providerSpecifications.add(providerSpecification);
      }
      return providerSpecification;
    }

    public String getAccessKeyCodeForProvider(UUID providerUUID) {
      return getProviderSpecProperty(
          providerUUID, spec -> spec.accessKeyCode, u -> u.accessKeyCode);
    }

    public UUID getImageBundleUUIDForProvider(UUID providerUUID) {
      return getProviderSpecProperty(
          providerUUID, spec -> spec.imageBundleUUID, u -> u.imageBundleUUID);
    }

    public Map<String, String> getInstanceTagsForProvider(UUID providerUUID) {
      return getProviderSpecProperty(providerUUID, spec -> spec.instanceTags, u -> u.instanceTags);
    }

    public Integer getCGroupSizeForProvider(UUID providerUUID) {
      return getProviderSpecProperty(
          providerUUID,
          spec -> {
            HierarchicalNodesSpec.NodeSpec tserverSpec =
                spec.getNodesSpecs().getTserverSpecification();
            return tserverSpec != null ? tserverSpec.getCgroupSize() : null;
          },
          UserIntent::getCgroupSize);
    }

    public CloudType getProviderType(UUID providerUUID) {
      return getProviderSpecProperty(providerUUID, spec -> spec.providerType, u -> u.providerType);
    }

    public K8SNodeResourceSpec getTserverK8SNodeResourceSpec(UUID providerUUID) {
      return getProviderSpecProperty(
          providerUUID,
          spec -> {
            HierarchicalNodesSpec.NodeSpec tserverSpec =
                spec.getNodesSpecs().getNodesSpec().getTserverSpecification();
            return tserverSpec != null ? tserverSpec.getK8SNodeResourceSpec() : null;
          },
          u -> u.tserverK8SNodeResourceSpec);
    }

    public String getAwsInstanceProfileForProvider(UUID providerUUID) {
      return getProviderSpecProperty(
          providerUUID, spec -> spec.awsInstanceProfile, u -> u.awsArnString);
    }

    public K8SNodeResourceSpec getMasterK8SNodeResourceSpec(UUID providerUUID) {
      return getProviderSpecProperty(
          providerUUID,
          spec -> {
            HierarchicalNodesSpec.NodeSpec masterSpec =
                spec.getNodesSpecs().getNodesSpec().getMasterSpecification();
            return masterSpec != null ? masterSpec.getK8SNodeResourceSpec() : null;
          },
          u -> u.masterK8SNodeResourceSpec);
    }

    public void setProviderInstanceTags(UUID providerUUID, Map<String, String> instanceTags) {
      setProviderSpecProperty(
          providerUUID, pc -> pc.instanceTags = instanceTags, u -> u.instanceTags = instanceTags);
    }

    public void setProviderAccessKey(UUID providerUUID, String newAccessKeyCode) {
      setProviderSpecProperty(
          providerUUID,
          pc -> pc.accessKeyCode = newAccessKeyCode,
          u -> u.accessKeyCode = newAccessKeyCode);
    }

    public void setProviderImageBundleUUID(UUID providerUUID, UUID imageBundleUUID) {
      setProviderSpecProperty(
          providerUUID,
          pc -> pc.imageBundleUUID = imageBundleUUID,
          u -> u.imageBundleUUID = imageBundleUUID);
    }

    private <T> void setProviderSpecProperty(
        UUID providerUUID,
        Consumer<ProviderSpecification> specSetter,
        Consumer<UserIntent> oldSetter) {
      if (isMulticloudSupport()) {
        ProviderSpecification providerSpecification = getProviderSpecification(providerUUID);
        if (providerSpecification == null) {
          throw new IllegalArgumentException(
              "There is no provider specification for " + providerUUID);
        }
        specSetter.accept(providerSpecification);
        return;
      }
      if (!provider.equals(providerUUID.toString())) {
        throw new IllegalArgumentException("Incorrect provider UUID " + providerUUID);
      }
      oldSetter.accept(this);
    }

    private <T> T getProviderSpecProperty(
        UUID providerUUID,
        Function<ProviderSpecification, T> specGetter,
        Function<UserIntent, T> oldGetter) {
      if (isMulticloudSupport()) {
        ProviderSpecification providerSpecification = getProviderSpecification(providerUUID);
        if (providerSpecification == null) {
          throw new IllegalArgumentException(
              "There is no provider specification for " + providerUUID);
        }
        return specGetter.apply(providerSpecification);
      }
      if (!provider.equals(providerUUID.toString())) {
        throw new IllegalArgumentException(
            "Incorrect provider UUID " + providerUUID + " should be " + provider);
      }
      return oldGetter.apply(this);
    }

    @JsonIgnore
    public Optional<UUID> maybeGetSingleProviderUUID() {
      if (isMulticloudSupport()) {
        if (providerSpecifications.size() == 1) {
          return Optional.of(providerSpecifications.iterator().next().providerUUID);
        }
        return Optional.empty();
      }
      return Optional.of(UUID.fromString(provider));
    }

    private <T> T getNodeSpecProperty(
        UUID azUUID, ServerType serverType, Function<HierarchicalNodesSpec.NodeSpec, T> getter) {
      UUID providerUUID =
          maybeGetSingleProviderUUID().orElseGet(() -> Util.getProviderByAz(azUUID).getUuid());
      return getNodeSpecProperty(providerUUID, azUUID, serverType, getter);
    }

    private <T> T getNodeSpecProperty(
        UUID providerUUID,
        UUID azUUID,
        ServerType serverType,
        Function<HierarchicalNodesSpec.NodeSpec, T> getter) {
      ProviderSpecification providerSpecification = getProviderSpecification(providerUUID);
      HierarchicalNodesSpec.NodeSpec nodeSpecification =
          providerSpecification.calculateNodesSpecification(serverType, azUUID).getNodeSpec();
      return getter.apply(nodeSpecification);
    }

    public Integer getCGroupSize(@NotNull NodeDetails nodeDetails) {
      return getCGroupSize(nodeDetails.azUuid, nodeDetails.dedicatedTo);
    }

    public Integer getCGroupSize(UUID azUUID, ServerType serverType) {
      serverType = ensureServerType(serverType);
      if (isMulticloudSupport()) {
        return getNodeSpecProperty(
            azUUID, serverType, HierarchicalNodesSpec.NodeSpec::getCgroupSize);
      }
      OverridenDetails overridenDetails = getOverridenDetails(azUUID);
      if (overridenDetails.getCgroupSize() != null) {
        return overridenDetails.getCgroupSize();
      }
      return cgroupSize;
    }

    @JsonIgnore
    public Map<UUID, ProxyConfig> getProviderProxyConfigs() {
      Map<UUID, ProxyConfig> map = new HashMap<>();
      for (UUID providerUUID : getAllProviderUUIDs()) {
        ProxyConfig providerConfig =
            getProviderSpecProperty(
                providerUUID,
                ps -> {
                  if (ps.getNodesSpecs().getTserverSpecification() != null) {
                    return ps.getNodesSpecs().getTserverSpecification().getBackupProxyConfig();
                  }
                  return null;
                },
                u -> u.proxyConfig);
        if (providerConfig != null) {
          map.put(providerUUID, providerConfig);
        }
      }
      return map;
    }

    @JsonIgnore
    public Map<UUID, ProxyConfig> getAZProxyConfigMap() {
      if (isMulticloudSupport()) {
        Map<UUID, ProxyConfig> configs = new HashMap<>();
        for (UUID providerUUID : getAllProviderUUIDs()) {
          HierarchicalNodesSpec.traverseAZSpecs(
              providerUUID,
              getProviderSpecification(providerUUID).nodesSpecs,
              (azUUID, azSpec) -> {
                if (azSpec.getTserverSpecification() != null
                    && azSpec.getTserverSpecification().getBackupProxyConfig() != null) {
                  configs.put(azUUID, azSpec.getTserverSpecification().getBackupProxyConfig());
                }
              });
        }
        return configs;
      }
      if (userIntentOverrides != null) {
        return userIntentOverrides.getAZProxyConfigMap();
      }
      return null;
    }

    private ServerType ensureServerType(ServerType serverType) {
      if (!dedicatedNodes) {
        return ServerType.TSERVER;
      }
      if (serverType != UniverseTaskBase.ServerType.MASTER
          && serverType != UniverseTaskBase.ServerType.TSERVER) {
        return UniverseTaskBase.ServerType.TSERVER;
      }
      return serverType;
    }

    public String getBaseInstanceType(@NotNull UUID providerUUID) {
      return getBaseInstanceType(providerUUID, ServerType.TSERVER);
    }

    public String getBaseInstanceType(
        @NotNull UUID providerUUID, @Nullable UniverseTaskBase.ServerType serverType) {
      serverType = ensureServerType(serverType);
      if (isMulticloudSupport()) {
        return getNodeSpecProperty(
            providerUUID, null, serverType, HierarchicalNodesSpec.NodeSpec::getInstanceType);
      }
      return serverType == ServerType.MASTER && masterInstanceType != null
          ? masterInstanceType
          : instanceType;
    }

    public String getInstanceType(@Nullable UUID azUUID) {
      return getInstanceType(null, azUUID);
    }

    public String getInstanceType(
        @Nullable UniverseTaskBase.ServerType serverType, @Nullable UUID azUUID) {
      serverType = ensureServerType(serverType);
      if (isMulticloudSupport()) {
        return getNodeSpecProperty(
            azUUID, serverType, HierarchicalNodesSpec.NodeSpec::getInstanceType);
      }
      String result = instanceType;
      if (serverType == UniverseTaskBase.ServerType.MASTER
          && masterInstanceType != null
          && dedicatedNodes) {
        return masterInstanceType;
      }
      OverridenDetails overridenDetails = getOverridenDetails(serverType, azUUID);
      if (overridenDetails.getInstanceType() != null) {
        result = overridenDetails.getInstanceType();
        log.debug("Getting overriden instance type {} for az {}", result, azUUID);
      }
      return result;
    }

    public String getInstanceTypeForNode(NodeDetails nodeDetails) {
      return getInstanceType(nodeDetails.dedicatedTo, nodeDetails.getAzUuid());
    }

    /**
     * Returns the base (provider-level) device info for the given provider, defaulting to tserver.
     *
     * <p>Under multicloud support this may return a defensive copy of the resolved node-spec device
     * info, not the live stored value. Do not mutate the result in place; use setters / {@link
     * com.yugabyte.yw.common.ProviderInitializer} instead.
     *
     * @param providerUUID provider whose base device info to resolve
     * @return base device info, or {@code null} if unset
     */
    public DeviceInfo getBaseDeviceInfo(UUID providerUUID) {
      return getBaseDeviceInfo(providerUUID, ServerType.TSERVER);
    }

    /**
     * Returns the base (provider-level) device info for the given provider and server type.
     *
     * <p>Under multicloud support this may return a defensive copy of the resolved node-spec device
     * info, not the live stored value. Do not mutate the result in place; use setters / {@link
     * com.yugabyte.yw.common.ProviderInitializer} instead. For legacy single-provider intents the
     * returned reference is the stored {@code deviceInfo} / {@code masterDeviceInfo} field.
     *
     * @param providerUUID provider whose base device info to resolve
     * @param serverType tserver or master; non-dedicated master falls back to tserver
     * @return base device info, or {@code null} if unset
     */
    public DeviceInfo getBaseDeviceInfo(UUID providerUUID, ServerType serverType) {
      serverType = ensureServerType(serverType);
      if (isMulticloudSupport()) {
        return getNodeSpecProperty(
            providerUUID, null, serverType, HierarchicalNodesSpec.NodeSpec::getDeviceInfo);
      }
      return serverType == ServerType.MASTER ? masterDeviceInfo : deviceInfo;
    }

    public DeviceInfo evaluateDeviceInfoForNode(NodeDetails nodeDetails) {
      return evaluateDeviceInfoForAz(nodeDetails.getAzUuid(), nodeDetails.dedicatedTo);
    }

    public DeviceInfo evaluateDeviceInfoForAz(UUID azUUID, ServerType serverType) {
      serverType = ensureServerType(serverType);
      if (isMulticloudSupport()) {
        return getNodeSpecProperty(
            azUUID, serverType, HierarchicalNodesSpec.NodeSpec::getDeviceInfo);
      }
      if (dedicatedNodes && masterDeviceInfo != null && serverType == ServerType.MASTER) {
        OverridenDetails overridenDetails =
            getOverridenDetails(UniverseTaskBase.ServerType.MASTER, azUUID);
        if (overridenDetails.getDeviceInfo() != null) {
          // Dedicated masters use `masterDeviceInfo` (not `deviceInfo`, which describes tservers)
          // as
          // the base for AZ-level overrides. Using `deviceInfo` here silently drops any master-only
          // customization (e.g. a different `volumeSize` or `numVolumes`) whenever an AZ override
          // is
          // configured, and can produce Helm values that disagree with what's on the cluster - most
          // visibly during volume resize, where the resulting StatefulSet template diverges from
          // the
          // resized PVCs and the next helm upgrade attempts an immutable-field update.
          return mergeDeviceInfos(masterDeviceInfo, overridenDetails.getDeviceInfo());
        }
        return masterDeviceInfo;
      }
      OverridenDetails overridenDetails =
          getOverridenDetails(UniverseTaskBase.ServerType.TSERVER, azUUID);
      if (overridenDetails.getDeviceInfo() != null) {
        if (log.isTraceEnabled()) {
          log.trace(
              "Getting overriden device info {} for az {}",
              Json.toJson(overridenDetails.getDeviceInfo()),
              azUUID);
        }
        return mergeDeviceInfos(deviceInfo, overridenDetails.getDeviceInfo());
      }
      return deviceInfo;
    }

    public static DeviceInfo mergeDeviceInfos(
        DeviceInfo deviceInfo, DeviceInfo overridenDeviceInfo) {
      if (overridenDeviceInfo == null) {
        return deviceInfo.clone();
      }
      if (deviceInfo == null) {
        return overridenDeviceInfo.clone();
      }
      JsonNode original = Json.toJson(deviceInfo);
      JsonNode overriden = Json.toJson(overridenDeviceInfo);
      // deepMerge only skips nulls, but `storageClass` defaults to "" instead of null. Every other
      // DeviceInfo helper (mergeDeviceInfo/allNull/unsetFields) reads blank as "not overriden", so
      // drop it here too - otherwise a partially populated override (e.g. the v2 resize API's
      // per-process storage_spec, which carries only volume size) erases the storage class.
      if (StringUtils.isBlank(overridenDeviceInfo.storageClass)) {
        ((ObjectNode) overriden).remove("storageClass");
      }
      log.trace("Merging device info {} with {}", original, overriden);
      CommonUtils.deepMerge(original, overriden, true);
      log.trace("Device info after merging {}", original);
      return Json.fromJson(original, DeviceInfo.class);
    }

    public void updateAZVolumeOverrides(
        UserIntent other, Set<UUID> azs, Set<UUID> skipAZs, boolean isDedicatedMaster) {
      ServerType serverType = isDedicatedMaster ? ServerType.MASTER : ServerType.TSERVER;
      UserIntentOverrides otherOverridesClone =
          other.userIntentOverrides == null
              ? new UserIntentOverrides()
              : other.userIntentOverrides.clone();
      if (otherOverridesClone.getAzOverrides() == null) {
        otherOverridesClone.setAzOverrides(new HashMap<>());
      }

      UserIntentOverrides originalOverridesClone =
          this.getUserIntentOverrides() == null
              ? new UserIntentOverrides()
              : this.getUserIntentOverrides().clone();

      azs.stream()
          .filter(azUUID -> CollectionUtils.isEmpty(skipAZs) || !skipAZs.contains(azUUID))
          .forEach(
              azUUID -> {
                Consumer<AZOverrides> applyChangesConsumer =
                    (azO) -> {
                      DeviceInfo deviceInfo = null;
                      if (otherOverridesClone.getAzOverrides() != null
                          && otherOverridesClone.getAzOverrides().get(azUUID) != null) {
                        AZOverrides azOverrides = otherOverridesClone.getAzOverrides().get(azUUID);
                        if (azOverrides.getDeviceInfo() != null) {
                          deviceInfo = azOverrides.getDeviceInfo();
                        }

                        Consumer<PerProcessDetails> perProcessConsumer =
                            (perProc) -> {
                              DeviceInfo perProcDeviceInfo = null;
                              if (azOverrides.getPerProcess() != null
                                  && azOverrides.getPerProcess().containsKey(serverType)) {
                                if (azOverrides.getPerProcess().get(serverType).getDeviceInfo()
                                    != null) {
                                  perProcDeviceInfo =
                                      azOverrides.getPerProcess().get(serverType).getDeviceInfo();
                                }
                                perProc.setDeviceInfo(perProcDeviceInfo);
                              } else {
                                perProc.reset();
                              }
                            };
                        azO.updatePerProcess(serverType, perProcessConsumer);
                        azO.setDeviceInfo(deviceInfo);
                      } else {
                        azO.updatePerProcess(serverType, perProc -> perProc.reset());
                      }
                    };
                originalOverridesClone.updateAZOverride(azUUID, applyChangesConsumer);
              });
      this.setUserIntentOverrides(originalOverridesClone);
    }

    public ProxyConfig getProxyConfig(@Nullable UUID azUUID) {
      if (isMulticloudSupport()) {
        UUID providerUUID =
            maybeGetSingleProviderUUID().orElseGet(() -> Util.getProviderByAz(azUUID).getUuid());
        ProviderSpecification providerSpecification = getProviderSpecification(providerUUID);
        HierarchicalNodesSpec.NodeSpecInfo nodeSpecInfo =
            providerSpecification.calculateNodesSpecification(ServerType.TSERVER, azUUID);
        return nodeSpecInfo.getNodeSpec().getBackupProxyConfig();
      }
      OverridenDetails overridenDetails = getOverridenDetails(azUUID);
      if (overridenDetails.getProxyConfig() != null) {
        return overridenDetails.getProxyConfig();
      }
      return proxyConfig;
    }

    private <T> List<T> getAllProviderProperties(
        Function<ProviderSpecification, T> getter, Function<UserIntent, T> oldGetter) {
      return getAllProviderProperties(getter, oldGetter, false);
    }

    private <T> List<T> getAllProviderProperties(
        Function<ProviderSpecification, T> getter,
        Function<UserIntent, T> oldGetter,
        boolean acceptNulls) {
      List<T> result;
      if (isMulticloudSupport()) {
        result = providerSpecifications.stream().map(getter).collect(Collectors.toList());
      } else {
        result = Collections.singletonList(oldGetter.apply(this));
      }
      if (!acceptNulls) {
        return result.stream().filter(Objects::nonNull).collect(Collectors.toList());
      }
      return result;
    }

    @JsonIgnore
    public List<UUID> getAllImageBundles() {
      return getAllProviderProperties(ps -> ps.imageBundleUUID, u -> u.imageBundleUUID);
    }

    @JsonIgnore
    public Set<UUID> getAllProviderUUIDs() {
      // For tests to work.
      if (!isMulticloudSupport() && provider == null) {
        return Collections.emptySet();
      }
      return new HashSet<>(
          getAllProviderProperties(ps -> ps.providerUUID, u -> UUID.fromString(u.provider)));
    }

    @JsonIgnore
    public List<CloudType> getAllCloudTypes() {
      return getAllProviderProperties(ps -> ps.providerType, u -> u.providerType);
    }

    private OverridenDetails getOverridenDetails(@Nullable UUID azUUID) {
      return getOverridenDetails(null, azUUID);
    }

    private OverridenDetails getOverridenDetails(
        @Nullable UniverseTaskBase.ServerType serverType, @Nullable UUID azUUID) {
      OverridenDetails res = new OverridenDetails(); // Empty
      if (userIntentOverrides != null) {
        if (serverType != null) {
          res.mergeApply(userIntentOverrides.getPerProcess(), perProc -> perProc.get(serverType));
        }
        if (azUUID != null) {
          AZOverrides azOverrides =
              res.mergeApply(userIntentOverrides.getAzOverrides(), az -> az.get(azUUID));
          if (azOverrides != null && serverType != null) {
            res.mergeApply(azOverrides.getPerProcess(), perProc -> perProc.get(serverType));
          }
        }
      }
      return res;
    }

    @Override
    public int hashCode() {
      return new HashCodeBuilder(17, 37)
          .append(universeName)
          .append(provider)
          .append(providerType)
          .append(replicationFactor)
          .append(regionList)
          .append(preferredRegion)
          .append(instanceType)
          .append(numNodes)
          .append(ybSoftwareVersion)
          .append(accessKeyCode)
          .append(assignPublicIP)
          .append(useSpotInstance)
          .append(spotPrice)
          .append(assignStaticPublicIP)
          .append(useTimeSync)
          .append(useSystemd)
          .append(dedicatedNodes)
          .append(masterInstanceType)
          .append(masterInstanceType)
          .append(userIntentOverrides)
          .append(providerSpecifications)
          .build();
    }

    // NOTE: If new fields are checked, please add them to the toString() as well.
    @Override
    public boolean equals(Object obj) {
      if (this == obj) {
        return true;
      }
      if (obj == null || obj.getClass() != getClass()) {
        return false;
      }
      UserIntent other = (UserIntent) obj;
      if (universeName.equals(other.universeName)
          && provider.equals(other.provider)
          && providerType == other.providerType
          && replicationFactor == other.replicationFactor
          && compareRegionLists(regionList, other.regionList)
          && Objects.equals(preferredRegion, other.preferredRegion)
          && instanceType.equals(other.instanceType)
          && numNodes == other.numNodes
          && ybSoftwareVersion.equals(other.ybSoftwareVersion)
          && (accessKeyCode == null || accessKeyCode.equals(other.accessKeyCode))
          && assignPublicIP == other.assignPublicIP
          && useSpotInstance == other.useSpotInstance
          && spotPrice.equals(other.spotPrice)
          && assignStaticPublicIP == other.assignStaticPublicIP
          && useTimeSync == other.useTimeSync
          && useSystemd == other.useSystemd
          && dedicatedNodes == other.dedicatedNodes
          && Objects.equals(masterInstanceType, other.masterInstanceType)
          && Objects.equals(userIntentOverrides, other.userIntentOverrides)
          && Objects.equals(providerSpecifications, other.providerSpecifications)) {
        return true;
      }
      return false;
    }

    /**
     * Helper API to check if the set of regions is the same in two lists. Does not validate that
     * the UUIDs correspond to actual, existing Regions.
     *
     * @param left First list of Region UUIDs.
     * @param right Second list of Region UUIDs.
     * @return true if the unordered, unique set of UUIDs is the same in both lists, else false.
     */
    private static boolean compareRegionLists(List<UUID> left, List<UUID> right) {
      return (new HashSet<>(left)).equals(new HashSet<>(right));
    }

    @JsonIgnore
    public boolean isYSQLAuthEnabled() {
      boolean authEnabled = false;
      if (specificGFlags != null
          && specificGFlags.getPerProcessFlags() != null
          && specificGFlags.getPerProcessFlags().value.containsKey(ServerType.TSERVER)) {
        authEnabled =
            specificGFlags
                .getPerProcessFlags()
                .value
                .get(ServerType.TSERVER)
                .getOrDefault("ysql_enable_auth", "false")
                .equals("true");
      }
      return tserverGFlags.getOrDefault("ysql_enable_auth", "false").equals("true")
          || authEnabled
          || enableYSQLAuth;
    }

    @JsonIgnore
    public void updateUserIntentOverrides(Consumer<UserIntentOverrides> uIntentOverridesConsumer) {
      if (userIntentOverrides == null) {
        userIntentOverrides = new UserIntentOverrides();
      }
      uIntentOverridesConsumer.accept(userIntentOverrides);
      if (userIntentOverrides.allNull()) {
        userIntentOverrides = null;
      }
    }
  }

  @JsonIgnore
  // Returns true if universe object is in any known import related state.
  public boolean isImportedUniverse() {
    return importedState != ImportedState.NONE;
  }

  @JsonIgnore
  // Returns true if universe is allowed edits or node-actions.
  public boolean isUniverseEditable() {
    return capability == Capability.EDITS_ALLOWED;
  }

  /**
   * Helper API to remove node from nodeDetailSet
   *
   * @param nodeName Name of a particular node to remove from the containing nodeDetailsSet.
   */
  public void removeNode(String nodeName) {
    if (nodeDetailsSet != null) {
      nodeDetailsSet.removeIf(node -> node.nodeName.equals(nodeName));
    }
  }

  /**
   * Add a primary cluster with the specified UserIntent and PlacementInfo to the list of clusters
   * if one does not already exist. Otherwise, update the existing primary cluster with the
   * specified UserIntent and PlacementInfo.
   *
   * @param userIntent UserIntent describing the primary cluster.
   * @param placementInfo PlacementInfo describing the placement of the primary cluster.
   * @return the updated/inserted primary cluster.
   */
  public Cluster upsertPrimaryCluster(
      UserIntent userIntent, List<PartitionInfo> partitions, PlacementInfo placementInfo) {
    Cluster primaryCluster = getPrimaryCluster();
    if (primaryCluster != null) {
      if (userIntent != null) {
        primaryCluster.userIntent = userIntent;
      }
      if (placementInfo != null) {
        primaryCluster.placementInfo = placementInfo;
      }
      primaryCluster.setPartitions(partitions);
    } else {
      primaryCluster =
          new Cluster(ClusterType.PRIMARY, (userIntent == null) ? new UserIntent() : userIntent);
      primaryCluster.placementInfo = placementInfo;
      primaryCluster.setPartitions(partitions);
      clusters.add(primaryCluster);
    }
    return primaryCluster;
  }

  /**
   * Add a cluster with the specified UserIntent, PlacementInfo, and uuid to the list of clusters if
   * one does not already exist. Otherwise, update the existing cluster with the specified
   * UserIntent and PlacementInfo.
   *
   * @param userIntent UserIntent describing the cluster.
   * @param placementInfo PlacementInfo describing the placement of the cluster.
   * @param partitions List of geo partition infos.
   * @param clusterUuid uuid of the cluster we want to change.
   * @return the updated/inserted cluster.
   */
  public Cluster upsertCluster(
      UserIntent userIntent,
      List<PartitionInfo> partitions,
      PlacementInfo placementInfo,
      UUID clusterUuid) {
    return upsertCluster(userIntent, partitions, placementInfo, clusterUuid, ClusterType.ASYNC);
  }

  /**
   * Add a cluster with the specified UserIntent, PlacementInfo, and uuid to the list of clusters if
   * one does not already exist. Otherwise, update the existing cluster with the specified
   * UserIntent and PlacementInfo.
   *
   * @param userIntent UserIntent describing the cluster.
   * @param placementInfo PlacementInfo describing the placement of the cluster.
   * @param partitions List of geo partition infos.
   * @param clusterUuid uuid of the cluster we want to change.
   * @param clusterType type of the cluster we want to change.
   * @return the updated/inserted cluster.
   */
  public Cluster upsertCluster(
      UserIntent userIntent,
      List<PartitionInfo> partitions,
      PlacementInfo placementInfo,
      UUID clusterUuid,
      ClusterType clusterType) {
    Cluster cluster = getClusterByUuid(clusterUuid);
    if (cluster != null) {
      if (userIntent != null) {
        cluster.userIntent = userIntent;
      }
      if (placementInfo != null) {
        cluster.placementInfo = placementInfo;
      }
      cluster.setPartitions(partitions);
    } else {
      cluster = new Cluster(clusterType, userIntent == null ? new UserIntent() : userIntent);
      cluster.placementInfo = placementInfo;
      cluster.setPartitions(partitions);
      clusters.add(cluster);
    }
    cluster.setUuid(clusterUuid);
    return cluster;
  }

  /**
   * Delete a cluster with the specified uuid from the list of clusters.
   *
   * @param clusterUuid the uuid of the cluster we are deleting.
   */
  public void deleteCluster(UUID clusterUuid) {
    Cluster cluster = getClusterByUuid(clusterUuid);
    if (cluster == null) {
      throw new IllegalArgumentException(
          "UUID " + clusterUuid + " not found in universe " + getUniverseUUID());
    }

    clusters.remove(cluster);
  }

  /** Changes the managed load balancer state; an empty state is saved as null. */
  public void updateManagedLoadBalancerState(Consumer<ManagedLoadBalancerState> updater) {
    ManagedLoadBalancerState state =
        managedLoadBalancerState == null
            ? new ManagedLoadBalancerState()
            : managedLoadBalancerState;
    updater.accept(state);
    managedLoadBalancerState = state.isEmpty() ? null : state;
  }

  /**
   * Helper API to retrieve the Primary Cluster in the Universe represented by these Params.
   *
   * @return the Primary Cluster in the Universe represented by these Params or null if none exists.
   */
  @JsonIgnore
  public Cluster getPrimaryCluster() {
    List<Cluster> foundClusters =
        clusters.stream()
            .filter(c -> c.clusterType.equals(ClusterType.PRIMARY))
            .collect(Collectors.toList());
    if (foundClusters.size() > 1) {
      throw new RuntimeException(
          "Multiple primary clusters found in params for universe " + getUniverseUUID().toString());
    }
    return Iterables.getOnlyElement(foundClusters, null);
  }

  @JsonIgnore
  public Set<NodeDetails> getTServers() {
    Set<NodeDetails> Tservers = new HashSet<>();
    for (NodeDetails n : nodeDetailsSet) {
      if (n.isTserver) {
        Tservers.add(n);
      }
    }
    return Tservers;
  }

  /**
   * Helper API to retrieve all ReadOnly Clusters in the Universe represented by these Params.
   *
   * @return a list of all ReadOnly Clusters in the Universe represented by these Params.
   */
  @JsonIgnore
  public List<Cluster> getReadOnlyClusters() {
    return getClusterByType(ClusterType.ASYNC);
  }

  /**
   * Helper API to retrieve a Cluster in the Universe represented by these Params by its UUID.
   *
   * @return a list of all AddOns in the Universe represented by these Params.
   */
  @JsonIgnore
  public List<Cluster> getAddOnClusters() {
    return getClusterByType(ClusterType.ADDON);
  }

  @JsonIgnore
  public List<Cluster> getClusterByType(ClusterType clusterType) {
    return clusters.stream()
        .filter(c -> c.clusterType.equals(clusterType))
        .collect(Collectors.toList());
  }

  @JsonIgnore
  public List<Cluster> getNonPrimaryClusters() {
    return clusters.stream()
        .filter(c -> !c.clusterType.equals(ClusterType.PRIMARY))
        .collect(Collectors.toList());
  }

  /**
   * Helper API to retrieve the Cluster in the Universe corresponding to the given UUID.
   *
   * @param uuid UUID of the Cluster to retrieve.
   * @return The Cluster corresponding to the provided UUID or null if none exists.
   */
  @JsonIgnore
  public Cluster getClusterByUuid(UUID uuid) {
    if (uuid == null) {
      return getPrimaryCluster();
    }

    List<Cluster> foundClusters =
        clusters.stream().filter(c -> c.uuid.equals(uuid)).collect(Collectors.toList());

    if (foundClusters.size() > 1) {
      throw new RuntimeException(
          "Multiple clusters with uuid "
              + uuid.toString()
              + " found in params for universe "
              + getUniverseUUID().toString());
    }

    return Iterables.getOnlyElement(foundClusters, null);
  }

  /**
   * Sets each cluster's {@code ybcFlags} to those of the cluster with the same uuid in {@code
   * source}. A cluster with no match keeps its own.
   */
  public void copyYbcFlagsFrom(UniverseDefinitionTaskParams source) {
    for (Cluster cluster : clusters) {
      Cluster sourceCluster = source.getClusterByUuid(cluster.uuid);
      if (sourceCluster != null) {
        cluster.userIntent.ybcFlags = sourceCluster.userIntent.ybcFlags;
      }
    }
  }

  public UUID searchProviderUUIDByAz(UUID azUUID) {
    return clusters.stream()
        .map(c -> c.searchProviderUUIDByAz(azUUID))
        .filter(p -> p.isPresent())
        .findFirst()
        .map(o -> o.get())
        .orElseGet(() -> AvailabilityZone.getOrBadRequest(azUUID).getProvider().getUuid());
  }

  // the getter has some logic built around, as there are no other layer to
  // have such logic at a common place
  public UUID getClientRootCA() {
    return (rootCA != null && rootAndClientRootCASame) ? rootCA : clientRootCA;
  }

  public void setClientRootCA(UUID clientRootCA) {
    this.clientRootCA = clientRootCA;
  }

  @JsonIgnore
  public UUID getRawClientRootCA() {
    return clientRootCA;
  }

  /**
   * Helper API to retrieve nodes that are in a specified cluster.
   *
   * @param uuid UUID of the cluster that we want nodes from.
   * @return A Set of NodeDetails that are in the specified cluster.
   */
  @JsonIgnore
  public Set<NodeDetails> getNodesInCluster(UUID uuid) {
    if (nodeDetailsSet == null) {
      return null;
    }
    return nodeDetailsSet.stream().filter(n -> n.isInPlacement(uuid)).collect(Collectors.toSet());
  }

  /**
   * Helper API to retrieve tserver nodes that are in a specified cluster.
   *
   * @param uuid UUID of the cluster that we want tserver nodes from.
   * @return A Set of NodeDetails that are in the specified cluster.
   */
  @JsonIgnore
  public Set<NodeDetails> getTserverNodesInCluster(UUID uuid) {
    if (nodeDetailsSet == null) {
      return null;
    }
    return nodeDetailsSet.stream()
        .filter(n -> n.isInPlacement(uuid) && n.isTserver)
        .collect(Collectors.toSet());
  }

  @JsonIgnore
  public Cluster getClusterByNodeName(String nodeName) {
    NodeDetails node = Util.findByName(nodeDetailsSet, nodeName);
    if (node == null) {
      return null;
    }

    return getClusterByUuid(node.placementUuid);
  }

  @JsonIgnore
  public void setExistingLBs(List<Cluster> clusters) {
    Map<ClusterAZ, String> existingLBsMap = new HashMap<>();
    for (Cluster cluster : clusters) {
      if (cluster.userIntent.enableLB) {
        // Get AZs in cluster
        List<PlacementInfo.PlacementAZ> azList =
            PlacementInfoUtil.getAZsSortedByNumNodes(cluster.getOverallPlacement());
        for (PlacementInfo.PlacementAZ placementAZ : azList) {
          String lbName = placementAZ.lbName;
          AvailabilityZone az = AvailabilityZone.getOrBadRequest(placementAZ.uuid);
          if (!Strings.isNullOrEmpty(lbName)) {
            ClusterAZ clusterAZ = new ClusterAZ(cluster.uuid, az);
            existingLBsMap.computeIfAbsent(clusterAZ, v -> lbName);
          }
        }
      }
    }
    this.existingLBs = existingLBsMap;
  }

  public static class BaseConverter<T extends UniverseDefinitionTaskParams>
      extends StdConverter<T, T> {

    @Override
    public T convert(T taskParams) {
      if (taskParams.expectedUniverseVersion == null) {
        taskParams.expectedUniverseVersion = -1;
      }
      return taskParams;
    }
  }

  @ApiModelProperty(
      value =
          "WARNING: This is a preview API that could change. Previous software version related"
              + " data")
  @YbaApi(visibility = YbaApiVisibility.PREVIEW, sinceYBAVersion = "2.20.2.0")
  public PrevYBSoftwareConfig prevYBSoftwareConfig;

  @Data
  @JsonIgnoreProperties(ignoreUnknown = true)
  public static class PrevYBSoftwareConfig {

    @ApiModelProperty private String softwareVersion;

    @ApiModelProperty private int autoFlagConfigVersion;

    @ApiModelProperty private String targetUpgradeSoftwareVersion;

    // This is used to track if all tservers are upgraded to the target ysql major version
    @ApiModelProperty private boolean allTserversUpgradedToYsqlMajorVersion;

    @ApiModelProperty private boolean canRollbackCatalogUpgrade;

    @ApiModelProperty(
        value =
            "WARNING: This is a preview API that could change. True when canary upgrade is enabled"
                + " for this upgrade (task progress API)")
    @YbaApi(visibility = YbaApiVisibility.PREVIEW, sinceYBAVersion = "2026.1.0.0-b0")
    private boolean isCanaryUpgrade;

    @ApiModelProperty(
        value =
            "WARNING: This is a preview API that could change. Canary pause state when upgrade is"
                + " paused at a canary point")
    @YbaApi(visibility = YbaApiVisibility.PREVIEW, sinceYBAVersion = "2026.1.0.0-b0")
    private CanaryPauseState canaryPauseState = null;

    @ApiModelProperty(
        value =
            "WARNING: This is a preview API that could change. True once the canary"
                + " pauseAfterMasters checkpoint has been reached and resumed, so it is not"
                + " re-emitted on a subsequent abort+retry of the upgrade.")
    @YbaApi(visibility = YbaApiVisibility.PREVIEW, sinceYBAVersion = "2026.1.0.0-b0")
    private boolean masterPauseCompleted = false;

    @ApiModelProperty(
        value =
            "WARNING: This is a preview API that could change. Per-AZ master upgrade progress"
                + " (standard and canary)")
    @YbaApi(visibility = YbaApiVisibility.PREVIEW, sinceYBAVersion = "2026.1.0.0-b0")
    private List<AZUpgradeState> masterAZUpgradeStatesList = new ArrayList<>();

    @ApiModelProperty(
        value =
            "WARNING: This is a preview API that could change. Per-AZ tserver upgrade progress"
                + " (standard and canary)")
    @YbaApi(visibility = YbaApiVisibility.PREVIEW, sinceYBAVersion = "2026.1.0.0-b0")
    private List<AZUpgradeState> tserverAZUpgradeStatesList = new ArrayList<>();

    /**
     * After YBA restart or task failure, any AZ left {@link AZUpgradeStatus#IN_PROGRESS} should be
     * marked {@link AZUpgradeStatus#FAILED} so progress is not stuck mid-AZ.
     */
    public void markInProgressAzUpgradeStatusesAsFailed() {
      if (masterAZUpgradeStatesList != null) {
        for (AZUpgradeState s : masterAZUpgradeStatesList) {
          if (s.getStatus() == AZUpgradeStatus.IN_PROGRESS) {
            s.setStatus(AZUpgradeStatus.FAILED);
          }
        }
      }
      if (tserverAZUpgradeStatesList != null) {
        for (AZUpgradeState s : tserverAZUpgradeStatesList) {
          if (s.getStatus() == AZUpgradeStatus.IN_PROGRESS) {
            s.setStatus(AZUpgradeStatus.FAILED);
          }
        }
      }
    }
  }

  // XCluster: All the xCluster related code resides in this section.
  // --------------------------------------------------------------------------------
  @ApiModelProperty("XCluster related states in this universe")
  @JsonProperty("xclusterInfo")
  public XClusterInfo xClusterInfo = new XClusterInfo();

  @JsonGetter("xclusterInfo")
  XClusterInfo getXClusterInfo() {
    this.xClusterInfo.universeUuid = this.getUniverseUUID();
    return this.xClusterInfo;
  }

  @JsonIgnoreProperties(
      value = {"sourceXClusterConfigs", "targetXClusterConfigs"},
      allowGetters = true)
  @ToString
  public static class XClusterInfo {

    @ApiModelProperty("The value of certs_for_cdc_dir gflag")
    public String sourceRootCertDirPath;

    @JsonIgnore private UUID universeUuid;

    @JsonIgnore
    public boolean isSourceRootCertDirPathGflagConfigured() {
      return StringUtils.isNotBlank(sourceRootCertDirPath);
    }

    @ApiModelProperty(value = "The target universe's xcluster replication relationships")
    @JsonProperty(value = "targetXClusterConfigs", access = JsonProperty.Access.READ_ONLY)
    public List<UUID> getTargetXClusterConfigs() {
      if (universeUuid == null) {
        return new ArrayList<>();
      }
      return XClusterConfig.getByTargetUniverseUUID(universeUuid).stream()
          .map(xClusterConfig -> xClusterConfig.getUuid())
          .collect(Collectors.toList());
    }

    @ApiModelProperty(value = "The source universe's xcluster replication relationships")
    @JsonProperty(value = "sourceXClusterConfigs", access = JsonProperty.Access.READ_ONLY)
    public List<UUID> getSourceXClusterConfigs() {
      if (universeUuid == null) {
        return Collections.emptyList();
      }
      return XClusterConfig.getBySourceUniverseUUID(universeUuid).stream()
          .map(xClusterConfig -> xClusterConfig.getUuid())
          .collect(Collectors.toList());
    }
  }

  /**
   * It returns the path to the directory containing the source universe root certificates on the
   * target universe. It must be called with target universe as context.
   *
   * @return The path to the directory containing the source universe root certificates
   */
  @JsonIgnore
  public File getSourceRootCertDirPath() {
    Map<String, String> masterGflags =
        GFlagsUtil.getBaseGFlags(UniverseTaskBase.ServerType.MASTER, getPrimaryCluster(), clusters);
    Map<String, String> tserverGflags =
        GFlagsUtil.getBaseGFlags(
            UniverseTaskBase.ServerType.TSERVER, getPrimaryCluster(), clusters);
    String gflagValueOnMasters =
        masterGflags.get(XClusterConfigTaskBase.XCLUSTER_ROOT_CERTS_DIR_GFLAG);
    String gflagValueOnTServers =
        tserverGflags.get(XClusterConfigTaskBase.XCLUSTER_ROOT_CERTS_DIR_GFLAG);
    if (gflagValueOnMasters != null || gflagValueOnTServers != null) {
      if (!Objects.equals(gflagValueOnMasters, gflagValueOnTServers)) {
        throw new IllegalStateException(
            String.format(
                "%s gflag is different on masters (%s) and tservers (%s)",
                XClusterConfigTaskBase.XCLUSTER_ROOT_CERTS_DIR_GFLAG,
                gflagValueOnMasters,
                gflagValueOnTServers));
      }
      return new File(gflagValueOnMasters);
    }
    if (xClusterInfo.isSourceRootCertDirPathGflagConfigured()) {
      return new File(xClusterInfo.sourceRootCertDirPath);
    }
    return null;
  }

  /**
   * Returns true if task {@code taskUuid} owns this universe, as the updating task or the placement
   * modification task. Retry and rollback eligibility both require it.
   */
  @JsonIgnore
  public boolean isOwnedByTask(UUID taskUuid) {
    return taskUuid != null
        && (taskUuid.equals(updatingTaskUUID) || taskUuid.equals(placementModificationTaskUuid));
  }

  @JsonIgnore
  public boolean isUniverseBusyByTask() {
    return isUniverseBusyByTask(updateInProgress, updatingTask);
  }

  /** Whether a universe with these update fields is busy with a task other than a backup. */
  public static boolean isUniverseBusyByTask(boolean updateInProgress, TaskType updatingTask) {
    return updateInProgress
        && updatingTask != TaskType.BackupTable
        && updatingTask != TaskType.MultiTableBackup
        && updatingTask != TaskType.CreateBackup
        && updatingTask != TaskType.RestoreBackup;
  }
  // --------------------------------------------------------------------------------
  // End of XCluster.
}
