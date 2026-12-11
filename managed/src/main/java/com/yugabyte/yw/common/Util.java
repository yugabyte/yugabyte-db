// Copyright (c) YugabyteDB, Inc.
package com.yugabyte.yw.common;

import static com.google.common.base.Preconditions.checkArgument;
import static com.yugabyte.yw.common.PlacementInfoUtil.getNumMasters;
import static play.mvc.Http.Status.BAD_REQUEST;
import static play.mvc.Http.Status.INTERNAL_SERVER_ERROR;

import com.fasterxml.jackson.core.JsonProcessingException;
import com.fasterxml.jackson.databind.JsonNode;
import com.fasterxml.jackson.databind.ObjectMapper;
import com.fasterxml.jackson.databind.node.ArrayNode;
import com.fasterxml.jackson.databind.node.ObjectNode;
import com.fasterxml.jackson.databind.type.MapType;
import com.google.common.annotations.VisibleForTesting;
import com.google.common.collect.HashMultimap;
import com.google.common.collect.ImmutableList;
import com.google.common.collect.ImmutableMap;
import com.google.common.collect.ImmutableSet;
import com.google.common.collect.SetMultimap;
import com.typesafe.config.Config;
import com.yugabyte.yw.cloud.PublicCloudConstants.Architecture;
import com.yugabyte.yw.cloud.PublicCloudConstants.OsType;
import com.yugabyte.yw.commissioner.Common.CloudType;
import com.yugabyte.yw.commissioner.tasks.UniverseTaskBase;
import com.yugabyte.yw.common.config.GlobalConfKeys;
import com.yugabyte.yw.common.config.ProviderConfKeys;
import com.yugabyte.yw.common.config.RuntimeConfGetter;
import com.yugabyte.yw.common.gflags.GFlagsUtil;
import com.yugabyte.yw.common.logging.LogUtil;
import com.yugabyte.yw.common.utils.Pair;
import com.yugabyte.yw.controllers.RequestContext;
import com.yugabyte.yw.controllers.TokenAuthenticator;
import com.yugabyte.yw.forms.HierarchicalNodesSpec;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams.Cluster;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams.ClusterType;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams.UserIntent;
import com.yugabyte.yw.models.AttachDetachSpec;
import com.yugabyte.yw.models.AvailabilityZone;
import com.yugabyte.yw.models.Customer;
import com.yugabyte.yw.models.CustomerTask;
import com.yugabyte.yw.models.ImageBundle;
import com.yugabyte.yw.models.InstanceType;
import com.yugabyte.yw.models.InstanceType.VolumeDetails;
import com.yugabyte.yw.models.Provider;
import com.yugabyte.yw.models.TaskInfo;
import com.yugabyte.yw.models.Universe;
import com.yugabyte.yw.models.Universe.UniverseUpdater;
import com.yugabyte.yw.models.Users;
import com.yugabyte.yw.models.extended.UserWithFeatures;
import com.yugabyte.yw.models.helpers.DeviceInfo;
import com.yugabyte.yw.models.helpers.NodeDetails;
import io.ebean.DB;
import io.ebean.DataIntegrityException;
import io.swagger.annotations.ApiModel;
import jakarta.persistence.PersistenceException;
import java.io.BufferedInputStream;
import java.io.BufferedOutputStream;
import java.io.File;
import java.io.FileInputStream;
import java.io.FileOutputStream;
import java.io.IOException;
import java.math.BigDecimal;
import java.net.InetAddress;
import java.net.InetSocketAddress;
import java.net.MalformedURLException;
import java.net.Socket;
import java.net.URL;
import java.net.UnknownHostException;
import java.nio.ByteBuffer;
import java.nio.file.Files;
import java.nio.file.Path;
import java.nio.file.Paths;
import java.nio.file.attribute.PosixFilePermission;
import java.security.DigestInputStream;
import java.security.MessageDigest;
import java.security.SecureRandom;
import java.text.ParseException;
import java.text.SimpleDateFormat;
import java.time.Duration;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.Base64;
import java.util.Collection;
import java.util.Collections;
import java.util.Date;
import java.util.HashMap;
import java.util.HashSet;
import java.util.Iterator;
import java.util.List;
import java.util.Map;
import java.util.Objects;
import java.util.Optional;
import java.util.Set;
import java.util.TimeZone;
import java.util.UUID;
import java.util.concurrent.ConcurrentHashMap;
import java.util.concurrent.TimeUnit;
import java.util.function.Consumer;
import java.util.function.Function;
import java.util.function.Predicate;
import java.util.regex.Matcher;
import java.util.regex.Pattern;
import java.util.stream.Collectors;
import java.util.stream.IntStream;
import java.util.stream.Stream;
import java.util.zip.GZIPInputStream;
import java.util.zip.GZIPOutputStream;
import javax.annotation.Nullable;
import lombok.AllArgsConstructor;
import lombok.Builder;
import lombok.Value;
import lombok.extern.jackson.Jacksonized;
import lombok.extern.slf4j.Slf4j;
import org.apache.commons.codec.binary.Hex;
import org.apache.commons.collections4.CollectionUtils;
import org.apache.commons.collections4.MapUtils;
import org.apache.commons.compress.archivers.tar.TarArchiveEntry;
import org.apache.commons.compress.archivers.tar.TarArchiveInputStream;
import org.apache.commons.compress.archivers.tar.TarArchiveOutputStream;
import org.apache.commons.io.FileUtils;
import org.apache.commons.io.IOUtils;
import org.apache.commons.lang3.RandomStringUtils;
import org.apache.commons.lang3.StringUtils;
import org.apache.commons.validator.routines.InetAddressValidator;
import org.postgresql.util.PSQLException;
import org.postgresql.util.PSQLState;
import org.postgresql.util.ServerErrorMessage;
import org.slf4j.MDC;
import play.libs.Json;

@Slf4j
public class Util {
  private static final Map<UUID, Process> processMap = new ConcurrentHashMap<>();

  private static final Pattern FSTAB_UUID_LINE =
      Pattern.compile("^UUID=([^\\s]+)\\s+([^\\s]+)\\s+");

  public static final UUID NULL_UUID = UUID.fromString("00000000-0000-0000-0000-000000000000");
  public static final String YSQL_PASSWORD_KEYWORD = "PASSWORD";
  public static final String REDACTED_YSQL_QUERY = "<YSQL query>";
  public static final String DEFAULT_YSQL_USERNAME = "yugabyte";
  public static final String DEFAULT_YSQL_PASSWORD = "yugabyte";
  public static final String DEFAULT_YSQL_ADMIN_ROLE_NAME = "yb_superuser";
  public static final String DEFAULT_YCQL_USERNAME = "cassandra";
  public static final String DEFAULT_YCQL_PASSWORD = "cassandra";
  public static final String YUGABYTE_DB = "yugabyte";
  public static final String CONSISTENCY_CHECK_TABLE_NAME = "yba_consistency_check";
  public static final String SLOW_QUERIES_AGGREGATATION_TABLE = "slow_queries_data";
  public static final int MIN_NUM_BACKUPS_TO_RETAIN = 3;
  public static final String REDACT = "REDACTED";
  public static final String KEY_LOCATION_SUFFIX = "/backup_keys.json";
  public static final String SYSTEM_PLATFORM_DB = "system_platform";
  public static final String WRITE_READ_TABLE = "write_read_test";
  public static final int YB_SCHEDULER_INTERVAL = 2;
  public static final String DEFAULT_YB_SSH_USER = "yugabyte";
  public static final String DEFAULT_SUDO_SSH_USER = "centos";

  public static final String AZ = "AZ";
  public static final String GCS = "GCS";
  public static final String S3 = "S3";
  public static final String OCI = "OCI";
  public static final String NFS = "NFS";
  public static final String HTTP = "HTTP";

  public static final String CUSTOMERS = "customers";
  public static final String UNIVERSES = "universes";
  public static final String USERS = "users";
  public static final String ROLE = "role";
  public static final String UNIVERSE_UUID = "universeUUID";
  public static final String SOURCE_UNIVERSE_UUID = "sourceUniverseUUID";
  public static final String TARGET_UNIVERSE_UUID = "targetUniverseUUID";
  // The universe that owns a backup schedule, in the schedule row (V2 schedule delete authz).
  public static final String OWNER_UUID = "ownerUUID";
  // Nested path into TaskInfo.taskParams used by the V2 task rollback authz to resolve the
  // universe from a failed task (mirrors the V1 rollback @Resource path).
  public static final String TASK_PARAMS_UNIVERSE_UUID = "taskParams.universeUUID";

  public static final String AVAILABLE_MEMORY = "MemAvailable";

  public static final String UNIVERSE_NAME_REGEX = "^[a-zA-Z0-9]([-a-zA-Z0-9]*[a-zA-Z0-9])?$";

  /**
   * Conservative safe-set for string values that are interpolated directly into shell or sed
   * command fragments. Matches only ASCII letters, digits, dot, underscore, and hyphen. This is a
   * security check (preventing shell-quote escape, command injection, and sed metacharacters), not
   * a schema rule -- it must not be relaxed without auditing every interpolation site.
   */
  public static final Pattern SHELL_SAFE_IDENTIFIER = Pattern.compile("[A-Za-z0-9._-]+");

  public static final int POSTGRES_PASSWORD_LENGTH = 20;

  /** Safe-set of characters for generated Postgres passwords. */
  public static final String POSTGRES_PASSWORD_ALLOWED_CHARS =
      "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz!@^*0123456789";

  public static final double EPSILON = 0.000001d;

  public static final String K8S_YBC_COMPATIBLE_DB_VERSION = "2.17.3.0-b62";

  public static final String YBDB_ROLLBACK_DB_VERSION = "2.20.2.0-b1";

  public static final String GFLAG_GROUPS_STABLE_VERSION = "2024.1.0.0-b129";

  public static final String GFLAG_GROUPS_PREVIEW_VERSION = "2.23.0.0-b416";

  public static final String CONNECTION_POOLING_PREVIEW_VERSION = "2.25.0.0";
  public static final String CONNECTION_POOLING_STABLE_VERSION = "2024.2.0.0";

  // This is when the DB side removed the need for "enable_ysql_conn_mgr" flag in
  // "allowed_preview_flags_csv".
  public static final String CONNECTION_POOLING_DB_PREVIEW_FLAG_PREVIEW_VERSION = "2.25.1.0-b184";
  public static final String CONNECTION_POOLING_DB_PREVIEW_FLAG_STABLE_VERSION = "2024.2.1.0-b185";

  public static final String MULTITENANCY_SUPPORTED_DB_VERSION_PREVIEW = "2.29.0.0-b650";
  public static final String MULTITENANCY_SUPPORTED_DB_VERSION_STABLE = "2026.1.0.0-b0";

  public static final String AUTO_FLAG_FILENAME = "auto_flags.json";

  public static final String GFLAG_GROUPS_FILENAME = "gflag_groups.json";

  public static final String DB_VERSION_METADATA_FILENAME = "version_metadata.json";

  public static final String LIVE_QUERY_TIMEOUTS = "yb.query_stats.live_queries.ws";

  public static final String YB_RELEASES_PATH = "yb.releases.path";

  public static final String YB_NODE_UI_WS_KEY = "yb.node_ui.ws";

  public static final String K8S_POD_FQDN_TEMPLATE =
      "{pod_name}.{service_name}.{namespace}.svc.{cluster_domain}";

  public static final Pattern YBA_VERSION_PATTERN =
      Pattern.compile("^(\\d+.\\d+.\\d+.\\d+)(-(b(\\d+)|(\\w+)))?$");

  /* The following DBs are reserved for system activity */
  public static final List<String> RESERVED_DBS =
      List.of("template0", "template1", "system_platform");

  public static final List<String> SPECIAL_CHARACTERS_STRING_LIST =
      ImmutableList.of("!", "@", "#", "$", "%", "^", "&", "*");

  public static final String PATTERN_FOR_UUID =
      "[0-9a-fA-F]{8}-[0-9a-fA-F]{4}-[0-9a-fA-F]{4}-[0-9a-fA-F]{4}-[0-9a-fA-F]{12}";
  public static final String PATTERN_FOR_HOST = ".+:[0-9]{4,5}";

  private static final Map<String, Long> GO_DURATION_UNITS_TO_NANOS =
      ImmutableMap.<String, Long>builder()
          .put("s", TimeUnit.SECONDS.toNanos(1))
          .put("m", TimeUnit.MINUTES.toNanos(1))
          .put("h", TimeUnit.HOURS.toNanos(1))
          .put("d", TimeUnit.DAYS.toNanos(1))
          .put("ms", TimeUnit.MILLISECONDS.toNanos(1))
          .put("us", TimeUnit.MICROSECONDS.toNanos(1))
          .put("\u00b5s", TimeUnit.MICROSECONDS.toNanos(1))
          .put("ns", 1L)
          .build();

  private static final Pattern GO_DURATION_REGEX =
      Pattern.compile("(\\d+)(ms|us|\\u00b5s|ns|s|m|h|d)");

  private static final Set<String> FILTERED_INSTANCE_KEYS_FOR_LOGGING =
      ImmutableSet.of("name", "id", "private_ip", "private_dns", "is_running", "region", "zone");

  public static final String HTTP_SCHEME = "http://";

  public static final String HTTPS_SCHEME = "https://";

  public static final String RESTORE_BACKUP_TASK_FILE = "RestoreBackupTaskInfo.json";

  public static final String RESTORE_BACKUP_CUSTOMER_TASK_FILE =
      "RestoreBackupCustomerTaskInfo.json";

  /** Plain, strict mapper; read stored JSON with Json.mapper(). Shared: never configure it. */
  public static final ObjectMapper OBJECT_MAPPER = new ObjectMapper();

  public static final MapType MAP_STRING_STRING_JSON_TYPE =
      OBJECT_MAPPER.getTypeFactory().constructMapType(HashMap.class, String.class, String.class);

  public static volatile String YBA_VERSION;

  static volatile boolean YBA_SHUTDOWN_STARTED = false;

  public static String getYbaVersion() {
    return YBA_VERSION;
  }

  public static void setYbaVersion(String version) {
    YBA_VERSION = version;
  }

  @VisibleForTesting
  public static void resetYbaShutdownStarted() {
    YBA_SHUTDOWN_STARTED = false;
  }

  @VisibleForTesting
  public static void setYbaShutdownStarted(boolean started) {
    YBA_SHUTDOWN_STARTED = started;
  }

  /**
   * Returns a list of Inet address objects in the proxy tier. This is needed by Cassandra clients.
   */
  public static List<InetSocketAddress> getNodesAsInet(UUID universeUUID) {
    return getNodesAsInet(Universe.getOrBadRequest(universeUUID));
  }

  /**
   * Returns a list of Inet address objects in the proxy tier of the given universe snapshot. This
   * is needed by Cassandra clients.
   */
  public static List<InetSocketAddress> getNodesAsInet(Universe universe) {
    List<InetSocketAddress> inetAddrs = new ArrayList<>();
    for (String address : universe.getYQLServerAddresses().split(",")) {
      String[] splitAddress = address.split(":");
      String privateIp = splitAddress[0];
      int yqlRPCPort = Integer.parseInt(splitAddress[1]);
      inetAddrs.add(new InetSocketAddress(privateIp, yqlRPCPort));
    }
    return inetAddrs;
  }

  // A '"'"'-escaped, doubled (inside format('...')) or plain password literal, ';' optional. The
  // lookaheads keep a quote in the password from ending the match or making a plain one doubled.
  private static final Pattern YSQL_PASSWORD_LITERAL =
      Pattern.compile(
          "(?i)"
              + YSQL_PASSWORD_KEYWORD
              + "\\s+(?:'\"'\"'.*?'\"'\"'(?=[;\\s\"]|$)"
              + "|''(?=[^'])(?:[^']|'''')*''"
              + "|'(?:[^']|'')*')");

  public static String redactYsqlQuery(String input) {
    return YSQL_PASSWORD_LITERAL.matcher(input).replaceAll(YSQL_PASSWORD_KEYWORD + " " + REDACT);
  }

  /**
   * Returns UUID representation of ID string without dashes For eg.
   * 87d2d6473b3645f7ba56d9e3f7dae239 becomes 87d2d647-3b36-45f7-ba56-d9e3f7dae239
   */
  public static UUID getUUIDRepresentation(String id) {
    if (id.length() != 32 || id.contains("-")) {
      return null;
    }
    String uuidWithHyphens =
        new StringBuilder(36)
            .append(id, 0, 8)
            .append('-')
            .append(id, 8, 12)
            .append('-')
            .append(id, 12, 16)
            .append('-')
            .append(id, 16, 20)
            .append('-')
            .append(id, 20, 32)
            .toString();
    return UUID.fromString(uuidWithHyphens);
  }

  public static String getIdRepresentation(UUID uuid) {
    if (uuid == null) {
      return null;
    }
    return uuid.toString().replace("-", "");
  }

  /**
   * Returns a map of nodes in the ToBeAdded state in the given set of nodes.
   *
   * @param nodes nodes to examine for the Create/Edit operation
   * @return Map of AZUUID to number of desired nodes in the AZ
   */
  public static HashMap<UUID, Integer> toBeAddedAzUuidToNumNodes(Collection<NodeDetails> nodes) {
    HashMap<UUID, Integer> toBeAddedAzUUIDToNumNodes = new HashMap<>();
    if (nodes == null || nodes.isEmpty()) {
      return toBeAddedAzUUIDToNumNodes;
    }
    for (NodeDetails currentNode : nodes) {
      if (currentNode.state == NodeDetails.NodeState.ToBeAdded) {
        UUID currentAZUUID = currentNode.azUuid;
        toBeAddedAzUUIDToNumNodes.put(
            currentAZUUID, toBeAddedAzUUIDToNumNodes.getOrDefault(currentAZUUID, 0) + 1);
      }
    }
    return toBeAddedAzUUIDToNumNodes;
  }

  /**
   * Create a custom node prefix name from the given parameters.
   *
   * @param custId customer id owing the universe.
   * @param univName universe name.
   * @return The custom node prefix name.
   */
  public static String getNodePrefix(Long custId, String univName) {
    Customer c = Customer.find.query().where().eq("id", custId).findOne();
    if (c == null) {
      throw new RuntimeException("Invalid Customer Id: " + custId);
    }
    return String.format("yb-%s-%s", c.getCode(), univName);
  }

  /**
   * Method returns a map of azUUID to number of master's per AZ.
   *
   * @param nodeDetailsSet The nodeDetailSet in the universe where masters are to be mapped.
   * @return Map of azUUID to numMastersInAZ.
   */
  private static Map<UUID, Integer> getMastersToAZMap(Collection<NodeDetails> nodeDetailsSet) {
    Map<UUID, Integer> mastersToAZMap = new HashMap<>();
    for (NodeDetails currentNode : nodeDetailsSet) {
      if (currentNode.isMaster) {
        mastersToAZMap.put(
            currentNode.azUuid, mastersToAZMap.getOrDefault(currentNode.azUuid, 0) + 1);
      } else {
        mastersToAZMap.putIfAbsent(currentNode.azUuid, 0);
      }
    }
    log.info("Masters to AZ :" + mastersToAZMap);
    return mastersToAZMap;
  }

  /*
   * Helper function to check if the set of nodes are in a single AZ or spread
   * across multiple AZ's
   */
  public static boolean isSingleAZ(Collection<NodeDetails> nodeDetailsSet) {
    UUID firstAZ = null;
    for (NodeDetails node : nodeDetailsSet) {
      UUID azUuid = node.azUuid;
      if (firstAZ == null) {
        firstAZ = azUuid;
        continue;
      }

      if (!firstAZ.equals(azUuid)) {
        return false;
      }
    }

    return true;
  }

  /**
   * API detects if addition of a master to the same AZ of current node makes master quorum get
   * closer to satisfying the replication factor requirements.
   *
   * @param currentNode the node whose AZ is checked.
   * @param nodeDetailsSet collection of nodes in a universe.
   * @param numMastersToBeAdded number of masters to be added.
   * @return true if starting a master on the node will enhance master replication of the universe.
   */
  @VisibleForTesting
  static boolean needMasterQuorumRestore(
      NodeDetails currentNode, Set<NodeDetails> nodeDetailsSet, long numMastersToBeAdded) {
    Map<UUID, Integer> mastersToAZMap = getMastersToAZMap(nodeDetailsSet);

    // If this is a single AZ deploy or if no master in current AZ, then start a
    // master.
    if (isSingleAZ(nodeDetailsSet) || mastersToAZMap.get(currentNode.azUuid) == 0) {
      return true;
    }

    Map<UUID, Integer> azToNumStoppedNodesMap = getAZToStoppedNodesCountMap(nodeDetailsSet);
    int numStoppedMasters = 0;
    for (UUID azUUID : azToNumStoppedNodesMap.keySet()) {
      if (azUUID != currentNode.azUuid
          && (!mastersToAZMap.containsKey(azUUID) || mastersToAZMap.get(azUUID) == 0)) {
        numStoppedMasters++;
      }
    }
    log.info("Masters: numStopped {}, numToBeAdded {}", numStoppedMasters, numMastersToBeAdded);

    return numStoppedMasters < numMastersToBeAdded;
  }

  /**
   * Method returns a map of azuuid to number of nodes stopped per az.
   *
   * @param nodeDetailsSet The set of nodes that need to be mapped.
   * @return Map of azUUID to num stopped nodes in that AZ.
   */
  private static Map<UUID, Integer> getAZToStoppedNodesCountMap(Set<NodeDetails> nodeDetailsSet) {
    Map<UUID, Integer> azToNumStoppedNodesMap = new HashMap<>();
    for (NodeDetails currentNode : nodeDetailsSet) {
      if (currentNode.state == NodeDetails.NodeState.Stopped
          || currentNode.state == NodeDetails.NodeState.Removed
          || currentNode.state == NodeDetails.NodeState.Decommissioned) {
        azToNumStoppedNodesMap.put(
            currentNode.azUuid, azToNumStoppedNodesMap.getOrDefault(currentNode.azUuid, 0) + 1);
      }
    }
    log.info("AZ to stopped count {}", azToNumStoppedNodesMap);
    return azToNumStoppedNodesMap;
  }

  /**
   * Checks if the universe needs a new master spawned on the current node.
   *
   * @param currentNode candidate node to be used to potentially spawn a master.
   * @param universe Universe to check for under replicated masters.
   * @return true if universe has fewer number of masters than RF.
   */
  public static boolean areMastersUnderReplicated(NodeDetails currentNode, Universe universe) {
    Cluster cluster = universe.getCluster(currentNode.placementUuid);
    if ((cluster == null) || (cluster.clusterType != ClusterType.PRIMARY)) {
      return false;
    }

    UniverseDefinitionTaskParams universeDetails = universe.getUniverseDetails();
    Set<NodeDetails> nodes = universeDetails.nodeDetailsSet;
    long numMasters = getNumMasters(nodes);
    int replFactor = universeDetails.getPrimaryCluster().userIntent.replicationFactor;
    log.info("RF = {} , numMasters = {}", replFactor, numMasters);

    return replFactor > numMasters
        && needMasterQuorumRestore(currentNode, nodes, replFactor - numMasters);
  }

  public static String UNIVERSE_NAME_ERROR_MESG =
      String.format(
          "Invalid universe name format, regex used for validation is %s.", UNIVERSE_NAME_REGEX);

  // Validate the universe name pattern.
  public static boolean isValidUniverseNameFormat(String univName) {
    return univName.matches(UNIVERSE_NAME_REGEX);
  }

  /**
   * Whether the given value is safe to interpolate verbatim into a shell or sed command fragment
   * (e.g., a single-quoted s-command separator). Returns false for null. Tighter than any product
   * schema rule by design -- see {@link #SHELL_SAFE_IDENTIFIER}.
   */
  public static boolean isShellSafeIdentifier(String value) {
    return value != null && SHELL_SAFE_IDENTIFIER.matcher(value).matches();
  }

  // Helper API to create a CSV of any keys present in existing map but not in new
  // map.
  public static String getKeysNotPresent(Map<String, String> existing, Map<String, String> newMap) {
    Set<String> keysNotPresent = new HashSet<>();
    Set<String> existingKeySet = existing.keySet();
    Set<String> newKeySet = newMap.keySet();
    for (String key : existingKeySet) {
      if (!newKeySet.contains(key)) {
        keysNotPresent.add(key);
      }
    }
    log.info("KeysNotPresent  = " + keysNotPresent);

    return String.join(",", keysNotPresent);
  }

  public static JsonNode convertStringToJson(String inputString) {
    ObjectMapper mapper = new ObjectMapper();
    try {
      return mapper.readTree(inputString);
    } catch (IOException e) {
      throw new RuntimeException("I/O error reading json");
    }
  }

  public static String buildURL(String host, String endpoint) {
    try {
      return new URL("https", host, endpoint).toString();
    } catch (MalformedURLException e) {
      log.error("Error building request URL", e);

      return null;
    }
  }

  public static String unixTimeToString(long epochSec) {
    Date date = new Date(epochSec * 1000);
    SimpleDateFormat format = new SimpleDateFormat();

    return format.format(date);
  }

  /**
   * @deprecated Avoid using request body with Json ArrayNode as root. This is because
   *     for @ApiImplicitParam does not support that. Instead create a top level request object that
   *     wraps the array If at all, use this only for undocumented API
   */
  @Deprecated
  public static <T> List<T> parseJsonArray(String content, Class<T> elementType) {
    try {
      return Json.mapper()
          .readValue(
              content,
              Json.mapper().getTypeFactory().constructCollectionType(List.class, elementType));
    } catch (IOException e) {
      throw new PlatformServiceException(
          BAD_REQUEST,
          "Failed to parse List<"
              + elementType.getSimpleName()
              + ">"
              + " object: "
              + content
              + " error: "
              + e.getMessage());
    }
  }

  @ApiModel(value = "UniverseDetailSubset", description = "A small subset of universe information")
  @Value
  @Jacksonized
  @Builder
  @AllArgsConstructor
  public static class UniverseDetailSubset {
    UUID uuid;
    String name;
    boolean updateInProgress;
    boolean updateSucceeded;
    long creationDate;
    boolean universePaused;

    public UniverseDetailSubset(Universe universe) {
      UniverseDefinitionTaskParams universeDetails = universe.getUniverseDetails();
      uuid = universe.getUniverseUUID();
      name = universe.getName();
      updateInProgress = universeDetails.updateInProgress;
      updateSucceeded = universeDetails.updateSucceeded;
      creationDate = universe.getCreationDate().getTime();
      universePaused = universeDetails.universePaused;
    }
  }

  public static List<UniverseDetailSubset> getUniverseDetails(Set<Universe> universes) {
    List<UniverseDetailSubset> details = new ArrayList<>(universes.size());
    for (Universe universe : universes) {
      details.add(new UniverseDetailSubset(universe));
    }
    return details;
  }

  /**
   * This function checks if a given version string is on stable track or not. Eg: 2024.1.0.0-b1 for
   * stable and 2.23.0.0-b1 for preview.
   *
   * @param currentVersion
   * @param suppressFormatError
   * @return boolean true if stable, else false.
   */
  public static boolean isStableVersion(String currentVersion, boolean suppressFormatError) {
    String[] versionParts = currentVersion.split("-", 3);
    if (versionParts.length > 2) {
      currentVersion = versionParts[0] + "-" + versionParts[1];
    }

    Matcher versionMatcher = YBA_VERSION_PATTERN.matcher(currentVersion);
    if (versionMatcher.find()) {
      String[] v1Numbers = versionMatcher.group(1).split("\\.");
      int minorVersion = Integer.parseInt(v1Numbers[1]);
      if (v1Numbers[0].length() == 4 || (minorVersion % 2) == 0) {
        return true;
      }
    }
    return false;
  }

  /**
   * This is a new wrapper method on top of existing compareYbVersions() to compare YBA or YBDB
   * version strings. Use this method instead of other compareYbVersions() when you want to compare
   * if a feature exists across both preview and stable tracks. Must specify both a preview and a
   * stable version from when the feature exists. New versioning scheme is like: 2024.1.0.0-b1 for
   * stable and 2.23.0.0-b1 for preview. Use this method to compare any features after 2.21 or
   * 2024.1.
   *
   * @param currentVersion
   * @param stableVersion
   * @param previewVersion
   * @param suppressFormatError
   * @return
   */
  public static int compareYBVersions(
      String currentVersion,
      String stableVersion,
      String previewVersion,
      boolean suppressFormatError) {
    boolean isCurrentVersionStable = isStableVersion(currentVersion, suppressFormatError);
    return compareYbVersions(
        currentVersion,
        isCurrentVersionStable ? stableVersion : previewVersion,
        suppressFormatError);
  }

  public static boolean areYbVersionsEqual(String v1, String v2, boolean suppressFormatError) {
    return compareYbVersions(v1, v2, suppressFormatError) == 0;
  }

  /**
   * This method compares 2 version strings. Make sure to only compare stable with stable and
   * preview with preview if using this function. If you are not sure of either, use method {@link
   * com.yugabyte.yw.common.Util#compareYBVersions}.
   *
   * @param v1
   * @param v2
   * @return
   */
  public static int compareYbVersions(String v1, String v2) {

    return compareYbVersions(v1, v2, false);
  }

  /**
   * Compare v1 and v2 Strings. Returns 0 if the versions are equal, a positive integer if v1 is
   * newer than v2, a negative integer if v1 is older than v2. Make sure to only compare stable with
   * stable and preview with preview if using this function. If you are not sure of either, use
   * method {@link com.yugabyte.yw.common.Util#compareYBVersions}.
   *
   * @param v1
   * @param v2
   * @param suppressFormatError
   * @return
   */
  public static int compareYbVersions(String v1, String v2, boolean suppressFormatError) {
    // After the second dash, a user can add anything, and it will be ignored.
    String[] v1Parts = v1.split("-", 3);
    if (v1Parts.length > 2) {
      v1 = v1Parts[0] + "-" + v1Parts[1];
    }
    String[] v2Parts = v2.split("-", 3);
    if (v2Parts.length > 2) {
      v2 = v2Parts[0] + "-" + v2Parts[1];
    }

    Matcher v1Matcher = YBA_VERSION_PATTERN.matcher(v1);
    Matcher v2Matcher = YBA_VERSION_PATTERN.matcher(v2);

    if (v1Matcher.find() && v2Matcher.find()) {
      String[] v1Numbers = v1Matcher.group(1).split("\\.");
      String[] v2Numbers = v2Matcher.group(1).split("\\.");
      for (int i = 0; i < 4; i++) {
        int a = Integer.parseInt(v1Numbers[i]);
        int b = Integer.parseInt(v2Numbers[i]);
        if (a != b) {
          return a - b;
        }
      }

      String v1BuildNumber = v1Matcher.group(4);
      String v2BuildNumber = v2Matcher.group(4);
      // If one of the build number is null (i.e local build) then consider
      // versions as equal as we cannot compare between local builds
      // e.g: 2.5.2.0-b15 and 2.5.2.0-custom are considered equal
      // 2.5.2.0-custom1 and 2.5.2.0-custom2 are considered equal too
      if (v1BuildNumber != null && v2BuildNumber != null) {
        int a = Integer.parseInt(v1BuildNumber);
        int b = Integer.parseInt(v2BuildNumber);
        return a - b;
      }

      return 0;
    }

    if (suppressFormatError) {

      // If suppressFormat Error is true and the YB version strings
      // are unable to be parsed, we output the log for debugging purposes
      // and simply consider the versions as equal (similar to the custom
      // build logic above).

      String msg =
          String.format(
              "At least one YB version string out of %s and %s is unable to be parsed."
                  + " The two versions are treated as equal because"
                  + " suppressFormatError is set to true.",
              v1, v2);

      log.info(msg);

      return 0;
    }

    throw new RuntimeException("Unable to parse YB version strings");
  }

  public static void ensureYbVersionFormatValidOrThrow(String ybVersion) {
    // Phony comparison to check the version format.
    compareYbVersions(ybVersion, "0.0.0.0-b0", false /* suppressFormatError */);
  }

  public static boolean isYbVersionFormatValid(String ybVersion) {
    try {
      ensureYbVersionFormatValidOrThrow(ybVersion);
      return true;
    } catch (Exception ignore) {
      return false;
    }
  }

  public static String escapeSingleQuotesOnly(String src) {
    return src.replaceAll("'", "''");
  }

  public static void shutdownYbaProcess(int seconds) {
    // Background thread to exit YBA process
    Thread shutdownThread =
        new Thread(
            () -> {
              try {
                Thread.sleep(seconds * 1000 /* ms */);
                log.info("Shutting down via system exit.");
                System.exit(0);
              } catch (InterruptedException e) {
                log.warn("Interrupted during system exit.");
              }
            });
    // Watcher thread to forcibly halt JVM if exit hangs
    Thread haltThread =
        new Thread(
            () -> {
              try {
                shutdownThread.join((seconds * 1000) + 30000 /* add 30 seconds */);
                log.info("Shutting down via halt.");
                Runtime.getRuntime().halt(0);
              } catch (InterruptedException e) {
                log.warn("Interrupted during wait for exit.");
              }
            });
    YBA_SHUTDOWN_STARTED = true;
    shutdownThread.start();
    haltThread.start();
  }

  public static boolean hasYBAShutdownStarted() {
    return YBA_SHUTDOWN_STARTED;
  }

  @VisibleForTesting
  public static String removeEnclosingDoubleQuotes(String src) {
    if (src != null && src.startsWith("\"") && src.endsWith("\"")) {
      return src.substring(1, src.length() - 1);
    }
    return src;
  }

  public static void setPID(UUID uuid, Process pid) {
    processMap.put(uuid, pid);
  }

  public static Process getProcessOrBadRequest(UUID uuid) {
    if (processMap.get(uuid) == null) {
      throw new PlatformServiceException(
          BAD_REQUEST, "The process you want to stop is not in progress.");
    }
    return processMap.get(uuid);
  }

  public static void removeProcess(UUID uuid) {
    processMap.remove(uuid);
  }

  // It can be inferred that Platform only supports Base64 encryption
  // for Slow Query Credentials for now
  public static String decodeBase64(String input) {
    byte[] decodedBytes = Base64.getDecoder().decode(input);
    return new String(decodedBytes);
  }

  public static String encodeBase64(String input) {
    return Base64.getEncoder().encodeToString(input.getBytes());
  }

  public static String doubleToString(double value) {
    return BigDecimal.valueOf(value).stripTrailingZeros().toPlainString();
  }

  /**
   * Returns the Unix epoch timeStamp in microseconds provided the given timeStamp and it's format.
   */
  public static long microUnixTimeFromDateString(String timeStamp, String timeStampFormat)
      throws ParseException {
    SimpleDateFormat format = new SimpleDateFormat(timeStampFormat);
    try {
      long timeStampUnix = format.parse(timeStamp).getTime() * 1000L;
      return timeStampUnix;
    } catch (ParseException e) {
      throw e;
    }
  }

  public static String unixTimeToDateString(long unixTimestampMs, String dateFormat) {
    SimpleDateFormat formatter = new SimpleDateFormat(dateFormat);
    return formatter.format(new Date(unixTimestampMs));
  }

  public static String unixTimeToDateString(long unixTimestampMs, String dateFormat, TimeZone tz) {
    SimpleDateFormat formatter = new SimpleDateFormat(dateFormat);
    formatter.setTimeZone(tz);
    return formatter.format(new Date(unixTimestampMs));
  }

  public static String getHostname() {
    try {
      return InetAddress.getLocalHost().getHostName();
    } catch (UnknownHostException e) {
      log.error("Could not determine the hostname", e);
      return "";
    }
  }

  public static String getHostIP() {
    try {
      return InetAddress.getLocalHost().getHostAddress().toString();
    } catch (UnknownHostException e) {
      log.error("Could not determine the host IP", e);
      return "";
    }
  }

  public static String getYwHostnameOrIP() {
    String host = getHostname();
    // ignore localhost as this method is intended for producing an identifying label of YBA
    if (StringUtils.isNotBlank(host) && !host.equalsIgnoreCase("localhost")) {
      return host;
    }
    String ip = getHostIP();
    if (!ip.equalsIgnoreCase("127.0.0.1")) {
      return ip;
    }
    return "";
  }

  /**
   * Private IP from {@code node}, or from the on-disk universe row if the passed details have none.
   * Returns {@code null} when unresolved (blank IP, or node already removed from universe details).
   */
  public static String getNodeIp(Universe universe, NodeDetails node) {
    if (node != null
        && node.cloudInfo != null
        && StringUtils.isNotBlank(node.cloudInfo.private_ip)) {
      return node.cloudInfo.private_ip;
    }
    if (universe == null || node == null || node.nodeName == null) {
      return null;
    }
    NodeDetails onDiskNode = universe.getNode(node.nodeName);
    if (onDiskNode != null
        && onDiskNode.cloudInfo != null
        && StringUtils.isNotBlank(onDiskNode.cloudInfo.private_ip)) {
      return onDiskNode.cloudInfo.private_ip;
    }
    return null;
  }

  public static String getIpToUse(Universe universe, String nodeName, boolean cloudEnabled) {
    // For K8s the NodeDetails are only populated with nodeName, so need to fetch details
    // from Universe, which works for both K8s and VMs.
    NodeDetails nodeInUniverse = universe.getNode(nodeName);
    if (nodeInUniverse == null) {
      return null;
    }
    return getIpToUse(universe, nodeInUniverse, cloudEnabled);
  }

  public static String getIpToUse(
      Universe universe, NodeDetails nodeInUniverse, boolean cloudEnabled) {
    if (GFlagsUtil.isUseSecondaryIP(universe, nodeInUniverse, cloudEnabled)) {
      return nodeInUniverse.cloudInfo.secondary_private_ip;
    }
    return nodeInUniverse.cloudInfo.private_ip;
  }

  /**
   * Returns the node's private and secondary IPs, skipping unset ones. The master may report a
   * dual-NIC server by its secondary IP: secondary-IP mode binds it first, and legacy dual-net
   * tservers broadcast it.
   */
  public static Set<String> getNodeIps(NodeDetails node) {
    if (node == null || node.cloudInfo == null) {
      return Set.of();
    }
    return Stream.of(node.cloudInfo.private_ip, node.cloudInfo.secondary_private_ip)
        .filter(ip -> StringUtils.isNotBlank(ip) && !"null".equals(ip))
        .collect(Collectors.toSet());
  }

  /**
   * Maps each node's {@code secondary_private_ip} to its {@code private_ip}. Dual-NIC servers
   * advertise their secondary IP, while YBA reaches them by their private IP. Nodes without a
   * secondary IP, or with the same IP for both, are skipped.
   */
  public static Map<String, String> getSecondaryToPrivateIps(Collection<NodeDetails> nodes) {
    Map<String, String> result = new HashMap<>();
    for (NodeDetails node : nodes) {
      if (node == null || node.cloudInfo == null) {
        continue;
      }
      String primaryIp = node.cloudInfo.private_ip;
      String secondaryIp = node.cloudInfo.secondary_private_ip;
      if (StringUtils.isNotBlank(primaryIp)
          && !"null".equals(primaryIp)
          && StringUtils.isNotBlank(secondaryIp)
          && !"null".equals(secondaryIp)
          && !secondaryIp.equals(primaryIp)) {
        result.put(secondaryIp, primaryIp);
      }
    }
    return result;
  }

  // Generate a deterministic node UUID from the universe UUID and the node name.
  public static UUID generateNodeUUID(UUID universeUuid, String nodeName) {
    return UUID.nameUUIDFromBytes((universeUuid.toString() + nodeName).getBytes());
  }

  // Generate hash string of given length for a given name.
  // As each byte is represented by two hex chars, the length doubles.
  public static String hashString(String name) {
    int hashCode = name.hashCode();
    byte[] bytes = ByteBuffer.allocate(4).putInt(hashCode).array();
    return Hex.encodeHexString(bytes);
  }

  // Converts input string to base36 string of length 4.
  // return string will contain characters a-z, 0-9.
  public static String base36hash(String inputStr) {
    int hashCode = inputStr.hashCode();
    byte[] bytes = new byte[4];
    char[] chars = new char[4];
    for (int i = 0; i < bytes.length; i++) {
      // 1 byte.
      int val = hashCode & 0xFF;
      if (val >= 0 && val <= 9) {
        chars[i] = (char) ('0' + val);
      } else {
        chars[i] = (char) ('a' + (val - 10) % 26);
      }
      hashCode >>= 8;
    }
    return new String(chars);
  }

  // Sanitize kubernetes namespace name. Additional suffix length can be reserved.
  // Valid namespaces are not modified for backward compatibility.
  // Only the non-conforming ones which have passed the UNIVERSE_NAME_REGEX are sanitized.
  public static String sanitizeKubernetesNamespace(String name, int reserveSuffixLen) {
    // Max allowed namespace length is 63.
    int maxNamespaceLen = 63;
    int firstPartLength = maxNamespaceLen - reserveSuffixLen;
    checkArgument(firstPartLength > 0, "Invalid suffix length");
    checkArgument(name != null, "node prefix cannot be null");
    String sanitizedName = name.toLowerCase();
    if (sanitizedName.equals(name) && firstPartLength >= sanitizedName.length()) {
      // Backward compatibility taken care as old namespaces must have already passed this test for
      // k8s.
      return name;
    }
    // Decrease by 8 hash hex chars + 1 dash(-).
    firstPartLength -= 9;
    checkArgument(firstPartLength > 0, "Invalid suffix length");
    if (sanitizedName.length() > firstPartLength) {
      sanitizedName = sanitizedName.substring(0, firstPartLength);
      log.warn("Name {} is longer than {}, truncated to {}.", name, firstPartLength, sanitizedName);
    }
    return String.format("%s-%s", sanitizedName, hashString(name));
  }

  public static boolean canConvertJsonNode(JsonNode jsonNode, Class<?> toValueType) {
    try {
      Json.mapper().treeToValue(jsonNode, toValueType);
    } catch (JsonProcessingException e) {
      log.info(e.getMessage());
      return false;
    }
    return true;
  }

  public static boolean doubleEquals(double d1, double d2) {
    return Math.abs(d1 - d2) < Util.EPSILON;
  }

  public static boolean isTimeExpired(Date date) {
    return isTimeExpired(date, new Date());
  }

  /** Checks if the given date is past the current time or not. */
  public static boolean isTimeExpired(Date date, Date currentTime) {
    return currentTime.compareTo(date) >= 0 ? true : false;
  }

  public static synchronized Path getOrCreateDir(Path dirPath) {
    // Parent of path ending with a path component separator is the path itself.
    File dir = dirPath.toFile();
    if (!dir.exists() && !dir.mkdirs() && !dir.exists()) {
      throw new RuntimeException("Failed to create " + dirPath);
    }
    return dirPath;
  }

  // Older YBA versions restored files from the DB as 0400, which makes in-place rewrites fail with
  // "Permission denied" (PLAT-23953).
  public static void ensureOwnerWritable(Path file) throws IOException {
    if (Files.exists(file) && !Files.isWritable(file)) {
      Set<PosixFilePermission> permissions = new HashSet<>(Files.getPosixFilePermissions(file));
      permissions.add(PosixFilePermission.OWNER_WRITE);
      Files.setPosixFilePermissions(file, permissions);
    }
  }

  public static String getNodeHomeDir(UUID universeUUID, NodeDetails node) {
    Universe universe = Universe.getOrBadRequest(universeUUID);
    Provider provider = getProviderForNode(node, universe);
    if (provider.getCloudCode().equals(CloudType.kubernetes)) {
      return "/root";
    }
    return provider.getYbHome();
  }

  public static boolean isOnPremManualProvisioning(Universe universe) {
    return isOnPremManualProvisioning(universe.getUniverseDetails());
  }

  public static boolean isOnPremManualProvisioning(UniverseDefinitionTaskParams params) {
    return checkAnyProviderMatches(params, Provider::isManualOnprem);
  }

  public static void mergeProviderSpecifications(
      UserIntent userIntent,
      UserIntent newUserIntent,
      Consumer<HierarchicalNodesSpec.NodesSpecsMergeItem> merger) {
    for (UUID providerUUID : userIntent.getAllProviderUUIDs()) {
      UniverseDefinitionTaskParams.ProviderSpecification newProviderSpecification =
          newUserIntent.getProviderSpecification(providerUUID);
      UniverseDefinitionTaskParams.ProviderSpecification providerSpecification =
          userIntent.getProviderSpecification(providerUUID);
      if (newProviderSpecification == null) {
        throw new IllegalStateException("Missing new provider specification for " + providerUUID);
      }
      if (providerSpecification == null) {
        throw new IllegalStateException("Missing old provider specification for " + providerUUID);
      }
      providerSpecification.mergeNodesSpecification(newProviderSpecification, merger);
    }
  }

  public static boolean checkAnyProviderMatches(Cluster cluster, Predicate<CloudType> predicate) {
    return cluster.userIntent.getAllCloudTypes().stream().anyMatch(predicate);
  }

  public static boolean checkAnyProviderMatches(
      UniverseDefinitionTaskParams params, Predicate<Provider> predicate) {
    return params.clusters.stream()
        .flatMap(c -> c.userIntent.getAllProviderUUIDs().stream())
        .map(Provider::getOrBadRequest)
        .anyMatch(predicate);
  }

  public static CloudType getSingleProviderType(UserIntent userIntent) {
    Set<CloudType> allCloudTypes = new HashSet<>(userIntent.getAllCloudTypes());
    if (allCloudTypes.size() > 1) {
      throw new IllegalStateException(
          "Expected to have a single provider, but " + allCloudTypes + " found");
    }
    return allCloudTypes.iterator().next();
  }

  public static Provider getSingleProvider(Cluster cluster) {
    return getSingleProvider(cluster.userIntent);
  }

  public static Provider getSingleProvider(UserIntent userIntent) {
    return Provider.getOrBadRequest(getSingleProviderUUID(userIntent));
  }

  public static UUID getSingleProviderUUID(Cluster cluster) {
    return getSingleProviderUUID(cluster.userIntent);
  }

  public static UUID getSingleProviderUUID(UserIntent userIntent) {
    if (!userIntent.isMulticloudSupport()) {
      return userIntent.maybeGetSingleProviderUUID().orElseThrow();
    }
    Set<UUID> allProviderUUIDs = userIntent.getAllProviderUUIDs();
    if (allProviderUUIDs.size() > 1) {
      throw new IllegalStateException(
          "Expected to have a single provider, but " + allProviderUUIDs.size() + " found");
    }
    return allProviderUUIDs.iterator().next();
  }

  public static Set<NodeDetails> filterByProviderType(
      Collection<NodeDetails> nodes, Collection<Cluster> clusters, CloudType expectedType) {
    Map<UUID, Cluster> clusterMap =
        clusters.stream().collect(Collectors.toMap(c -> c.uuid, c -> c));
    return nodes.stream()
        .filter(
            n -> {
              Cluster cluster = clusterMap.get(n.placementUuid);
              return cluster.getProviderCloudType(n) == expectedType;
            })
        .collect(Collectors.toSet());
  }

  public static Collection<Provider> getAllProviders(UniverseDefinitionTaskParams taskParams) {
    return taskParams.clusters.stream()
        .flatMap(c -> c.userIntent.getAllProviderUUIDs().stream())
        .distinct()
        .map(Provider::getOrBadRequest)
        .collect(Collectors.toSet());
  }

  /**
   * For V1 API responses: when a cluster has exactly one {@link
   * UniverseDefinitionTaskParams.ProviderSpecification}, project it onto the legacy flat UserIntent
   * fields and clear {@code providerSpecifications} so clients see the old schema.
   *
   * <p>No-op for multi-provider intents, and for a specification the legacy fields can't hold
   * ({@link UniverseDefinitionTaskParams.ProviderSpecification#isRepresentableAsLegacyFields}): V1
   * clients then get it as providerSpecifications, as for several providers, because a V1 edit
   * converts the legacy fields back and would lose the rest. Mutates {@code userIntent} in place -
   * callers must clone before invoking if the intent is shared with persisted universe state.
   */
  public static void convertSingleProviderSpecToOldSchema(
      RuntimeConfGetter confGetter, UserIntent userIntent) {
    if (userIntent == null
        || userIntent.providerSpecifications == null
        || userIntent.providerSpecifications.size() != 1
        || !userIntent.providerSpecifications.get(0).isRepresentableAsLegacyFields()
        || !Util.isMulticloudEnabled(confGetter, userIntent.getAllCloudTypes().iterator().next())) {
      return;
    }
    UniverseDefinitionTaskParams.ProviderSpecification spec =
        userIntent.providerSpecifications.get(0);
    fillOldSchemaFieldsFromProviderSpecification(userIntent, spec);
    userIntent.providerSpecifications = null;
  }

  /**
   * Like {@link #convertSingleProviderSpecToOldSchema}, without checking whether multicloud is
   * enabled. The intent must have exactly one provider specification, and the legacy fields must be
   * able to hold it: callers skip a cluster that {@link UserIntent#isProviderSpecsOnly}.
   */
  public static void doConvertSingleProviderSpecToOldSchema(UserIntent userIntent) {
    if (!userIntent.providerSpecifications.get(0).isRepresentableAsLegacyFields()) {
      throw new IllegalStateException(
          "Provider specification can't be converted to the single-provider fields");
    }
    fillOldSchemaFieldsFromProviderSpecification(
        userIntent, userIntent.providerSpecifications.get(0));
    userIntent.providerSpecifications = null;
  }

  /** Applies {@link #convertSingleProviderSpecToOldSchema} to every cluster in {@code params}. */
  public static void convertSingleProviderSpecsToOldSchema(
      RuntimeConfGetter confGetter, UniverseDefinitionTaskParams params) {
    if (params == null || params.clusters == null) {
      return;
    }
    for (Cluster cluster : params.clusters) {
      if (cluster != null && cluster.userIntent != null) {
        convertSingleProviderSpecToOldSchema(confGetter, cluster.userIntent);
      }
    }
  }

  /** Whether the V2 API converts between the legacy fields and a single ProviderSpecification. */
  public static boolean isV2LegacyFieldsConversionEnabled(RuntimeConfGetter confGetter) {
    return confGetter.getGlobalConf(GlobalConfKeys.multicloudV2LegacyFieldsConversion);
  }

  /**
   * For V2 API responses: a cluster that is not on provider_specs ({@link
   * UserIntent#isProviderSpecsOnly}) shows its single provider specification as the legacy fields,
   * as V1 does, whether or not multicloud is enabled now. Nothing is converted when {@link
   * GlobalConfKeys#multicloudV2LegacyFieldsConversion} is off. Mutates {@code params} in place.
   */
  public static void convertSingleProviderSpecsToOldSchemaForV2(
      RuntimeConfGetter confGetter, UniverseDefinitionTaskParams params) {
    if (params == null
        || params.clusters == null
        || !isV2LegacyFieldsConversionEnabled(confGetter)) {
      return;
    }
    for (Cluster cluster : params.clusters) {
      UserIntent userIntent = cluster == null ? null : cluster.userIntent;
      if (userIntent != null
          && !userIntent.isProviderSpecsOnly()
          && userIntent.providerSpecifications != null
          && userIntent.providerSpecifications.size() == 1) {
        doConvertSingleProviderSpecToOldSchema(userIntent);
      }
    }
  }

  /**
   * For V2 API write paths: with {@link GlobalConfKeys#multicloudV2LegacyFieldsConversion} off, the
   * V2 API shows a stored provider specification only as provider_specs, so each cluster that has
   * one is on provider_specs from here on ({@link UserIntent#useProviderSpecs}).
   */
  public static void markProviderSpecsClustersWithoutConversionForV2(
      RuntimeConfGetter confGetter, UniverseDefinitionTaskParams details) {
    if (isV2LegacyFieldsConversionEnabled(confGetter)) {
      return;
    }
    for (Cluster cluster : details.clusters) {
      if (cluster.userIntent.isMulticloudSupport()) {
        cluster.userIntent.useProviderSpecs = true;
      }
    }
  }

  /**
   * For V2 API write paths: {@link #convertOldSchemaToProviderSpecifications}, as V1 does, unless
   * {@link GlobalConfKeys#multicloudV2LegacyFieldsConversion} is off.
   */
  public static void convertOldSchemaToProviderSpecificationsForV2(
      RuntimeConfGetter confGetter, UniverseDefinitionTaskParams params) {
    if (isV2LegacyFieldsConversionEnabled(confGetter)) {
      convertOldSchemaToProviderSpecifications(confGetter, params);
    }
  }

  /**
   * For V1 API write paths: convert a legacy single-provider UserIntent into a
   * ProviderSpecification. If the intent already has a single ProviderSpecification, missing old
   * fields are filled from it first, then the Spec is rebuilt from the (possibly request-updated)
   * old fields so inbound flat updates are not ignored by dual-read Spec accessors.
   *
   * <p>No-op when there are multiple providers already in {@code providerSpecifications}.
   */
  public static void convertOldSchemaToProviderSpecification(
      RuntimeConfGetter confGetter, UserIntent userIntent) {
    if (userIntent == null) {
      return;
    }
    // Should not have provider specifications.
    if (userIntent.isMulticloudSupport()) {
      return;
    }
    if (StringUtils.isBlank(userIntent.provider)) {
      // If there is no provider - cannot convert.
      return;
    }
    if (userIntent.providerType == null) {
      Provider provider = Provider.getOrBadRequest(UUID.fromString(userIntent.provider));
      userIntent.providerType = provider.getCloudCode();
    }
    if (!Util.isMulticloudEnabled(confGetter, userIntent.providerType)) {
      return;
    }
    doConvertOldSchemaToProviderSpecification(userIntent);
  }

  /**
   * Moves the legacy single-provider fields of {@code userIntent} into one ProviderSpecification,
   * without checking whether multicloud is enabled. V2 uses it where the cluster's state decides
   * instead: when a request moves a cluster to provider_specs, and to store a single provider
   * specification back after it was edited as the old fields. The intent must have a provider and
   * no provider specifications.
   */
  public static void doConvertOldSchemaToProviderSpecification(UserIntent userIntent) {
    if (userIntent.providerType == null) {
      Provider provider = Provider.getOrBadRequest(UUID.fromString(userIntent.provider));
      userIntent.providerType = provider.getCloudCode();
    }
    UUID providerUUID = UUID.fromString(userIntent.provider);
    UniverseDefinitionTaskParams.ProviderSpecification spec =
        new UniverseDefinitionTaskParams.ProviderSpecification();
    spec.setProviderUUID(providerUUID);
    spec.setProviderType(userIntent.providerType);
    spec.setAccessKeyCode(userIntent.accessKeyCode);
    spec.setAwsInstanceProfile(userIntent.awsArnString);
    spec.setImageBundleUUID(userIntent.imageBundleUUID);
    if (userIntent.instanceTags != null) {
      spec.setInstanceTags(new HashMap<>(userIntent.instanceTags));
    }
    spec.setEnableLoadBalancer(userIntent.enableLB);
    spec.setExposingServiceState(userIntent.enableExposingService);
    spec.setHelmOverrides(userIntent.universeOverrides);
    if (userIntent.azOverrides != null) {
      spec.setAzHelmOverrides(new HashMap<>(userIntent.azOverrides));
    }

    HierarchicalNodesSpec.NodeSpec tserverSpec =
        HierarchicalNodesSpec.NodeSpec.builder()
            .instanceType(userIntent.instanceType)
            .deviceInfo(userIntent.deviceInfo == null ? null : userIntent.deviceInfo.clone())
            .cgroupSize(userIntent.getCgroupSize())
            .backupProxyConfig(
                userIntent.getProxyConfig() == null ? null : userIntent.getProxyConfig().clone())
            .k8SNodeResourceSpec(
                userIntent.tserverK8SNodeResourceSpec == null
                    ? null
                    : userIntent.tserverK8SNodeResourceSpec.clone())
            .build();
    HierarchicalNodesSpec.NodeSpec masterSpec = null;
    if (userIntent.masterInstanceType != null
        || userIntent.masterDeviceInfo != null
        || userIntent.masterK8SNodeResourceSpec != null) {
      masterSpec =
          HierarchicalNodesSpec.NodeSpec.builder()
              .instanceType(userIntent.masterInstanceType)
              .deviceInfo(
                  userIntent.masterDeviceInfo == null ? null : userIntent.masterDeviceInfo.clone())
              .k8SNodeResourceSpec(
                  userIntent.masterK8SNodeResourceSpec == null
                      ? null
                      : userIntent.masterK8SNodeResourceSpec.clone())
              .build();
    }
    // Root-level per-process overrides (legacy) fold into root node specs.
    if (userIntent.getUserIntentOverrides() != null
        && MapUtils.isNotEmpty(userIntent.getUserIntentOverrides().getPerProcess())) {
      Map<UniverseTaskBase.ServerType, UniverseDefinitionTaskParams.PerProcessDetails> perProcess =
          userIntent.getUserIntentOverrides().getPerProcess();
      UniverseDefinitionTaskParams.PerProcessDetails tserverPerProcess =
          perProcess.get(UniverseTaskBase.ServerType.TSERVER);
      if (tserverPerProcess != null) {
        applyPerProcessDetailsToNodeSpec(tserverPerProcess, tserverSpec);
      }
      UniverseDefinitionTaskParams.PerProcessDetails masterPerProcess =
          perProcess.get(UniverseTaskBase.ServerType.MASTER);
      if (masterPerProcess != null) {
        if (masterSpec == null) {
          masterSpec = HierarchicalNodesSpec.NodeSpec.empty();
        }
        applyPerProcessDetailsToNodeSpec(masterPerProcess, masterSpec);
      }
    }

    HierarchicalNodesSpec.RootNodesSpec rootNodesSpec =
        HierarchicalNodesSpec.RootNodesSpec.builder()
            .tserverSpecification(tserverSpec)
            .masterSpecification(masterSpec)
            .build();
    if (userIntent.getUserIntentOverrides() != null
        && MapUtils.isNotEmpty(userIntent.getUserIntentOverrides().getAzOverrides())) {
      for (Map.Entry<UUID, UniverseDefinitionTaskParams.AZOverrides> entry :
          userIntent.getUserIntentOverrides().getAzOverrides().entrySet()) {
        AvailabilityZone az = AvailabilityZone.getOrBadRequest(entry.getKey());
        HierarchicalNodesSpec.RegionNodesSpec regionNodesSpec =
            rootNodesSpec.getOrCreateDescendant(az.getRegion().getCode());
        HierarchicalNodesSpec.AzNodesSpec azNodesSpec =
            regionNodesSpec.getOrCreateDescendant(az.getCode());
        applyAzOverridesToNodesSpec(entry.getValue(), azNodesSpec);
      }
    }
    rootNodesSpec.clean();
    rootNodesSpec.clearEmptyDescendants();
    spec.setNodesSpecs(rootNodesSpec);
    userIntent.providerSpecifications = new ArrayList<>();
    userIntent.providerSpecifications.add(spec);
    cleanOldProviderFields(userIntent);
  }

  public static void cleanOldProviderFields(UserIntent userIntent) {
    userIntent.provider = null;
    userIntent.providerType = null;
    userIntent.accessKeyCode = null;
    userIntent.awsArnString = null;
    userIntent.imageBundleUUID = null;
    userIntent.instanceTags = null;
    userIntent.instanceType = null;
    userIntent.masterInstanceType = null;
    userIntent.deviceInfo = null;
    userIntent.masterDeviceInfo = null;
    userIntent.universeOverrides = null;
    userIntent.azOverrides = null;
    userIntent.masterK8SNodeResourceSpec = null;
    userIntent.tserverK8SNodeResourceSpec = null;
    userIntent.setUserIntentOverrides(null);
    userIntent.setCgroupSize(null);
  }

  /**
   * Applies {@link #convertOldSchemaToProviderSpecification} to every cluster in {@code params}.
   */
  public static void convertOldSchemaToProviderSpecifications(
      RuntimeConfGetter confGetter, UniverseDefinitionTaskParams params) {
    if (params == null || params.clusters == null) {
      return;
    }
    for (Cluster cluster : params.clusters) {
      if (cluster != null) {
        convertOldSchemaToProviderSpecification(confGetter, cluster.userIntent);
      }
    }
  }

  /**
   * Applies {@link #convertOldSchemaToProviderSpecification} to each cluster of {@code params}
   * whose UUID {@code clusterUUIDPredicate} accepts, such as {@link
   * #isStoredWithProviderSpecifications}.
   */
  public static void convertOldSchemaToProviderSpecifications(
      RuntimeConfGetter confGetter,
      UniverseDefinitionTaskParams params,
      Predicate<UUID> clusterUUIDPredicate) {
    if (params == null || params.clusters == null) {
      return;
    }
    for (Cluster cluster : params.clusters) {
      if (cluster == null) {
        continue;
      }
      if (clusterUUIDPredicate.test(cluster.uuid)) {
        convertOldSchemaToProviderSpecification(confGetter, cluster.userIntent);
      }
    }
  }

  /** Copies ProviderSpecification fields onto the legacy flat UserIntent fields. */
  private static void fillOldSchemaFieldsFromProviderSpecification(
      UserIntent userIntent, UniverseDefinitionTaskParams.ProviderSpecification spec) {
    spec.validate(userIntent.dedicatedNodes, false);
    UUID providerUUID = spec.getProviderUUID();
    userIntent.provider = providerUUID.toString();
    userIntent.providerType = spec.getProviderType();
    userIntent.accessKeyCode = spec.getAccessKeyCode();
    userIntent.imageBundleUUID = spec.getImageBundleUUID();
    userIntent.instanceTags =
        spec.getInstanceTags() == null ? new HashMap<>() : new HashMap<>(spec.getInstanceTags());
    userIntent.awsArnString = spec.getAwsInstanceProfile();
    userIntent.enableLB = spec.isEnableLoadBalancer();
    userIntent.enableExposingService = spec.getExposingServiceState();
    userIntent.universeOverrides = spec.getHelmOverrides();

    userIntent.azOverrides =
        spec.getAzHelmOverrides() == null ? null : new HashMap<>(spec.getAzHelmOverrides());

    HierarchicalNodesSpec.RootNodesSpec nodesSpecs = spec.getNodesSpecs();
    HierarchicalNodesSpec.NodeSpec tserverSpec =
        nodesSpecs == null ? null : nodesSpecs.getTserverSpecification();
    if (tserverSpec != null) {
      userIntent.instanceType = tserverSpec.getInstanceType();
      userIntent.deviceInfo =
          tserverSpec.getDeviceInfo() == null ? null : tserverSpec.getDeviceInfo().clone();
      userIntent.setCgroupSize(tserverSpec.getCgroupSize());
      userIntent.setProxyConfig(
          tserverSpec.getBackupProxyConfig() == null
              ? null
              : tserverSpec.getBackupProxyConfig().clone());
      userIntent.tserverK8SNodeResourceSpec =
          tserverSpec.getK8SNodeResourceSpec() == null
              ? null
              : tserverSpec.getK8SNodeResourceSpec().clone();
    }
    HierarchicalNodesSpec.NodeSpec masterSpec =
        nodesSpecs == null ? null : nodesSpecs.getMasterSpecification();
    if (masterSpec != null) {
      userIntent.masterInstanceType = masterSpec.getInstanceType();
      userIntent.masterDeviceInfo =
          masterSpec.getDeviceInfo() == null ? null : masterSpec.getDeviceInfo().clone();

      userIntent.masterK8SNodeResourceSpec =
          masterSpec.getK8SNodeResourceSpec() == null
              ? null
              : masterSpec.getK8SNodeResourceSpec().clone();
    }

    if (nodesSpecs != null) {
      UniverseDefinitionTaskParams.UserIntentOverrides overrides =
          userIntent.getUserIntentOverrides() == null
              ? new UniverseDefinitionTaskParams.UserIntentOverrides()
              : userIntent.getUserIntentOverrides();
      // Only AZ-level specs: a spec with region-level ones isn't representable as these fields.
      if (nodesSpecs.getRegionNodesSpecs() != null) {
        Provider provider = Provider.getOrBadRequest(providerUUID);
        for (HierarchicalNodesSpec.RegionNodesSpec regionNodesSpec :
            nodesSpecs.getRegionNodesSpecs()) {
          if (regionNodesSpec.getAzNodesSpecs() != null) {
            for (HierarchicalNodesSpec.AzNodesSpec azNodesSpec :
                regionNodesSpec.getAzNodesSpecs()) {
              AvailabilityZone.maybeGetByCode(provider, azNodesSpec.getAzCode())
                  .ifPresent(
                      zone -> {
                        applyNodesSpecToAzOverrides(overrides, zone.getUuid(), azNodesSpec);
                      });
            }
          }
        }
      }
      if (overrides.allNull()) {
        userIntent.setUserIntentOverrides(null);
      } else {
        userIntent.setUserIntentOverrides(overrides);
      }
    }
  }

  private static void applyNodesSpecToAzOverrides(
      UniverseDefinitionTaskParams.UserIntentOverrides overrides,
      UUID azUUID,
      HierarchicalNodesSpec.NodesSpec nodesSpec) {
    if (nodesSpec == null) {
      return;
    }
    HierarchicalNodesSpec.NodeSpec tserver = nodesSpec.getTserverSpecification();
    HierarchicalNodesSpec.NodeSpec master = nodesSpec.getMasterSpecification();
    boolean tserverEmpty = tserver == null || tserver.isEmpty();
    boolean masterEmpty = master == null || master.isEmpty();
    if (tserverEmpty && masterEmpty) {
      return;
    }
    overrides.updateAZOverride(
        azUUID,
        azOverrides -> {
          // Unset fields keep the override's value, as HierarchicalNodesSpec.NodeSpec#mergeInto
          // resolves them.
          if (!tserverEmpty) {
            if (tserver.getInstanceType() != null) {
              azOverrides.setInstanceType(tserver.getInstanceType());
            }
            if (tserver.getDeviceInfo() != null) {
              azOverrides.setDeviceInfo(
                  UserIntent.mergeDeviceInfos(
                      azOverrides.getDeviceInfo(), tserver.getDeviceInfo()));
            }
            if (tserver.getCgroupSize() != null) {
              azOverrides.setCgroupSize(tserver.getCgroupSize());
            }
            if (tserver.getBackupProxyConfig() != null) {
              azOverrides.setProxyConfig(tserver.getBackupProxyConfig().clone());
            }
          }
          if (!masterEmpty
              && (master.getInstanceType() != null || master.getDeviceInfo() != null)) {
            azOverrides.updatePerProcess(
                UniverseTaskBase.ServerType.MASTER,
                perProcess -> {
                  if (master.getInstanceType() != null) {
                    perProcess.setInstanceType(master.getInstanceType());
                  }
                  if (master.getDeviceInfo() != null) {
                    perProcess.setDeviceInfo(
                        UserIntent.mergeDeviceInfos(
                            perProcess.getDeviceInfo(), master.getDeviceInfo()));
                  }
                });
          }
        });
  }

  private static void applyPerProcessDetailsToNodeSpec(
      UniverseDefinitionTaskParams.PerProcessDetails details,
      HierarchicalNodesSpec.NodeSpec nodeSpec) {
    if (details.getInstanceType() != null) {
      nodeSpec.setInstanceType(details.getInstanceType());
    }
    if (details.getDeviceInfo() != null) {
      nodeSpec.setDeviceInfo(details.getDeviceInfo().clone());
    }
  }

  private static void applyAzOverridesToNodesSpec(
      UniverseDefinitionTaskParams.AZOverrides azOverrides,
      HierarchicalNodesSpec.AzNodesSpec azNodesSpec) {
    if (azOverrides == null || azOverrides.allNull()) {
      return;
    }
    HierarchicalNodesSpec.NodeSpec tserver = azNodesSpec.getOrCreateTserverSpec();
    if (azOverrides.getInstanceType() != null) {
      tserver.setInstanceType(azOverrides.getInstanceType());
    }
    if (azOverrides.getDeviceInfo() != null) {
      tserver.setDeviceInfo(azOverrides.getDeviceInfo().clone());
    }
    if (azOverrides.getCgroupSize() != null) {
      tserver.setCgroupSize(azOverrides.getCgroupSize());
    }
    if (azOverrides.getProxyConfig() != null) {
      tserver.setBackupProxyConfig(azOverrides.getProxyConfig().clone());
    }
    if (MapUtils.isNotEmpty(azOverrides.getPerProcess())) {
      UniverseDefinitionTaskParams.PerProcessDetails tserverPerProcess =
          azOverrides.getPerProcess().get(UniverseTaskBase.ServerType.TSERVER);
      if (tserverPerProcess != null) {
        applyPerProcessDetailsToNodeSpec(tserverPerProcess, tserver);
      }
      UniverseDefinitionTaskParams.PerProcessDetails masterPerProcess =
          azOverrides.getPerProcess().get(UniverseTaskBase.ServerType.MASTER);
      if (masterPerProcess != null) {
        applyPerProcessDetailsToNodeSpec(masterPerProcess, azNodesSpec.getOrCreateMasterSpec());
      }
    }
  }

  /**
   * Validates that a custom linux_user is not specified for manual on-prem provisioned universes.
   * Manual on-prem node agents run as yugabyte user and cannot switch to other users.
   *
   * @param linuxUser The linux user specified in the request
   * @param universe The target universe
   * @throws PlatformServiceException if validation fails
   */
  public static void validateLinuxUserForOnPrem(String linuxUser, Universe universe) {
    if (StringUtils.isNotBlank(linuxUser)
        && !NodeManager.YUGABYTE_USER.equals(linuxUser)
        && isOnPremManualProvisioning(universe)) {
      throw new PlatformServiceException(
          BAD_REQUEST,
          "Cannot specify custom linux_user for manual on-prem provisioned universes. "
              + "Node agent runs as yugabyte user and cannot switch users.");
    }
  }

  public static boolean configureCgroup(
      Provider provider, boolean isForProvision, RuntimeConfGetter confGetter) {
    return configureCgroup(null, provider, isForProvision, confGetter);
  }

  public static boolean configureCgroup(
      @Nullable UserIntent userIntent,
      Provider provider,
      boolean isForProvision,
      RuntimeConfGetter confGetter) {
    if (userIntent != null && userIntent.isCpuCgroupConfigured()) {
      return true;
    }
    if (provider.getCloudCode().equals(CloudType.onprem)
        && provider.getDetails().getCloudInfo().onprem.enableMultiTenancy) {
      return true;
    }
    if (provider.getCloudCode().equals(CloudType.kubernetes)) {
      return false;
    }
    if (isForProvision && !(provider.getCloudCode().equals(CloudType.onprem))) {
      return confGetter.getConfForScope(provider, ProviderConfKeys.enableCgroupConfiguration);
    }
    return false;
  }

  /**
   * @param ybServerPackage
   * @return pair of string containing osType and archType of ybc-server-package
   */
  public static Pair<String, String> getYbcPackageDetailsFromYbServerPackage(
      String ybServerPackage) {
    String archType = null;
    if (ybServerPackage.contains(Architecture.x86_64.name().toLowerCase())) {
      archType = Architecture.x86_64.name();
    } else if (ybServerPackage.contains(Architecture.aarch64.name().toLowerCase())) {
      archType = Architecture.aarch64.name();
    } else {
      log.warn("Could not parse {} to x86_64 or aarch64", ybServerPackage);
      throw new RuntimeException(
          "Cannot install ybc on machines of arch types other than x86_64, aarch64");
    }

    // We are using standard open-source OS names in case of different arch.
    String osType = OsType.LINUX.toString();
    if (!archType.equals(Architecture.x86_64.name())) {
      osType = OsType.EL8.toString();
    }
    return new Pair<>(osType.toLowerCase(), archType.toLowerCase());
  }

  /**
   * Basic DNS address check which allows only alphanumeric characters and hyphen (-) in the name.
   * Hyphen cannot be at the beginning or at the end of a DNS label.
   */
  public static boolean isValidDNSAddress(String dns) {
    return dns.matches("^((?!-)[A-Za-z0-9-]+(?<!-)\\.)+[A-Za-z]+$");
  }

  public static Duration goDurationToJava(String goDuration) {
    if (StringUtils.isEmpty(goDuration)) {
      throw new IllegalArgumentException("Duration string can't be empty");
    }
    Matcher m = GO_DURATION_REGEX.matcher(goDuration);
    boolean found = false;
    long nanos = 0;
    while (m.find()) {
      found = true;
      long amount = Long.parseLong(m.group(1));
      String unit = m.group(2);
      long multiplier = GO_DURATION_UNITS_TO_NANOS.get(unit);
      nanos += amount * multiplier;
    }
    if (!found) {
      throw new IllegalArgumentException("Duration string " + goDuration + " is invalid");
    }
    return Duration.ofNanos(nanos);
  }

  /**
   * Adds the file/directory from filePath to the archive tarArchive starting at the parent location
   * in the archive
   *
   * @param filePath the directory/file we want to add to the archive.
   * @param parent the location where we are storing the directory/file in the archive, "" is the
   *     root of the archive
   * @param tarArchive the archive we want the directory/file be added to.
   */
  public static void addFilesToTarGZ(
      String filePath, String parent, TarArchiveOutputStream tarArchive) throws IOException {
    File file = new File(filePath);
    String entryName = parent + file.getName();
    tarArchive.putArchiveEntry(new TarArchiveEntry(file, entryName));
    if (file.isFile()) {
      try (FileInputStream fis = new FileInputStream(file);
          BufferedInputStream bis = new BufferedInputStream(fis)) {
        IOUtils.copy(bis, tarArchive);
        tarArchive.closeArchiveEntry();
      }
    } else if (file.isDirectory()) {
      // no content to copy so close archive entry
      tarArchive.closeArchiveEntry();
      for (File f : file.listFiles()) {
        addFilesToTarGZ(f.getAbsolutePath(), entryName + File.separator, tarArchive);
      }
    }
  }

  /**
   * Compress a given directory to .tar.gz and delete the original directory.
   *
   * @param dirPath path to the directory to compress
   * @return the path to the gzip.
   * @throws Exception
   */
  public static Path zipAndDeleteDir(Path dirPath) throws Exception {
    Path gzipPath = Paths.get(dirPath.toAbsolutePath().toString().concat(".tar.gz"));
    log.info(
        "Compressing the following directory: {} to {}",
        dirPath.toAbsolutePath().toString(),
        gzipPath.toAbsolutePath().toString());
    // Tar the directory and delete the original folder
    try (FileOutputStream fos = new FileOutputStream(gzipPath.toString());
        GZIPOutputStream gos = new GZIPOutputStream(new BufferedOutputStream(fos));
        TarArchiveOutputStream tarOS = new TarArchiveOutputStream(gos)) {

      tarOS.setLongFileMode(TarArchiveOutputStream.LONGFILE_POSIX);
      tarOS.setBigNumberMode(TarArchiveOutputStream.BIGNUMBER_POSIX);
      addFilesToTarGZ(dirPath.toString(), "", tarOS);
      log.info("Deleting directory: " + dirPath.toAbsolutePath().toString());
      FileUtils.deleteDirectory(new File(dirPath.toAbsolutePath().toString()));
    } catch (Exception e) {
      log.error(
          "Error while compressing the following directory: {}",
          dirPath.toAbsolutePath().toString());
      throw e;
    }
    return gzipPath;
  }

  /**
   * Adds the the file archive tarArchive in fileName
   *
   * @param file the file we want to add to the archive
   * @param fileName the location we want the file to be saved in the archive
   * @param tarArchive the archive we want the file be added to.
   */
  public static void copyFileToTarGZ(File file, String fileName, TarArchiveOutputStream tarArchive)
      throws IOException {
    tarArchive.putArchiveEntry(tarArchive.createArchiveEntry(file, fileName));
    try (FileInputStream fis = new FileInputStream(file);
        BufferedInputStream bis = new BufferedInputStream(fis)) {
      IOUtils.copy(bis, tarArchive);
      tarArchive.closeArchiveEntry();
    }
  }

  /**
   * Extracts the archive tarFile and untars to into folderPath directory
   *
   * @param tarFile the archive we want to sasve to folderPath
   * @param folderPath the directory where we want to extract the archive to
   */
  public static void extractFilesFromTarGZ(Path tarFile, String folderPath) throws IOException {
    TarArchiveEntry currentEntry;
    Files.createDirectories(Paths.get(folderPath));

    try (FileInputStream fis = new FileInputStream(tarFile.toFile());
        GZIPInputStream gis = new GZIPInputStream(new BufferedInputStream(fis));
        TarArchiveInputStream tis = new TarArchiveInputStream(gis)) {
      while ((currentEntry = tis.getNextEntry()) != null) {
        File destPath = new File(folderPath, currentEntry.getName());
        if (currentEntry.isDirectory()) {
          destPath.mkdirs();
        } else {
          destPath.createNewFile();
          try (FileOutputStream fos = new FileOutputStream(destPath)) {
            IOUtils.copy(tis, fos);
          }
        }
      }
    }
  }

  public static boolean isLocal(Cluster cluster) {
    return isLocal(cluster.userIntent);
  }

  public static boolean isLocal(UserIntent userIntent) {
    // Local should be the only cloud type.
    return userIntent.getAllCloudTypes().contains(CloudType.local);
  }

  public static boolean isKubernetesBased(Cluster cluster) {
    return isKubernetesBased(cluster.userIntent);
  }

  public static boolean isKubernetesBased(UserIntent userIntent) {
    // Kubernetes should be the only cloud type.
    return userIntent.getAllCloudTypes().contains(CloudType.kubernetes);
  }

  public static boolean isKubernetesBasedUniverse(Universe universe) {
    return isKubernetesBasedUniverse(universe.getUniverseDetails());
  }

  public static boolean isKubernetesBasedUniverse(UniverseDefinitionTaskParams params) {
    boolean isKubernetesUniverse = false;
    if (params.getPrimaryCluster() != null) {
      isKubernetesUniverse = isKubernetesBased(params.getPrimaryCluster());
    }
    for (Cluster cluster : params.getReadOnlyClusters()) {
      isKubernetesUniverse = isKubernetesUniverse || isKubernetesBased(cluster);
    }
    return isKubernetesUniverse;
  }

  /**
   * Caching function to prevent multiple reads of provider.
   *
   * @param universe
   * @return
   */
  public static Function<NodeDetails, Provider> getProviderGetter(Universe universe) {
    return getProviderGetter(universe.getUniverseDetails());
  }

  /**
   * Caching function to prevent multiple reads of provider.
   *
   * @param params
   * @return
   */
  public static Function<NodeDetails, Provider> getProviderGetter(
      UniverseDefinitionTaskParams params) {
    // Caching by AZ.
    Map<UUID, Provider> providerMap = new HashMap<>();
    return (n) ->
        providerMap.computeIfAbsent(
            n.azUuid, uuid -> getProviderForNode(n, params.getClusterByUuid(n.placementUuid)));
  }

  /**
   * Caching function to prevent multiple reads of provider.
   *
   * @param cluster
   * @return
   */
  public static Function<NodeDetails, Provider> getProviderGetter(Cluster cluster) {
    // Caching by AZ.
    Map<UUID, Provider> providerMap = new HashMap<>();
    return (n) -> providerMap.computeIfAbsent(n.azUuid, uuid -> getProviderForNode(n, cluster));
  }

  public static Set<UUID> getAllProviderUUIDs(Universe universe) {
    return universe.getUniverseDetails().clusters.stream()
        .flatMap(c -> c.userIntent.getAllProviderUUIDs().stream())
        .collect(Collectors.toSet());
  }

  public static boolean checkAnyProviderType(
      UserIntent userIntent, Predicate<CloudType> predicate) {
    return userIntent.getAllCloudTypes().stream().filter(predicate).findFirst().isPresent();
  }

  public static String getYbcNodeIp(Universe universe) {
    List<NodeDetails> nodeList = universe.getRunningTserversInPrimaryCluster();
    return nodeList.get(0).cloudInfo.private_ip;
  }

  public static String computeFileChecksum(Path filePath, String checksumAlgorithm)
      throws Exception {
    checksumAlgorithm = checksumAlgorithm.toUpperCase();
    if (checksumAlgorithm.equals("SHA1")) {
      checksumAlgorithm = "SHA-1";
    } else if (checksumAlgorithm.equals("SHA256")) {
      checksumAlgorithm = "SHA-256";
    }
    MessageDigest md = MessageDigest.getInstance(checksumAlgorithm);
    try (DigestInputStream dis =
        new DigestInputStream(
            new BufferedInputStream(new FileInputStream(filePath.toFile())), md)) {
      while (dis.read() != -1)
        ; // Empty loop to clear the data
      md = dis.getMessageDigest();
      // Convert the digest to String.
      StringBuilder result = new StringBuilder();
      for (byte b : md.digest()) {
        result.append(String.format("%02x", b));
      }
      return result.toString().toLowerCase();
    }
  }

  public static String maybeGetEmailFromContext() {
    return Optional.ofNullable(RequestContext.getIfPresent(TokenAuthenticator.USER))
        .map(UserWithFeatures::getUser)
        .map(Users::getEmail)
        .map(Object::toString)
        .orElse("Unknown");
  }

  public static Universe lockUniverse(Universe universe) {
    UniverseUpdater updater =
        u -> {
          UniverseDefinitionTaskParams universeDetails = u.getUniverseDetails();
          universeDetails.updateInProgress = true;
          universeDetails.updateSucceeded = false;
          u.setUniverseDetails(universeDetails);
        };
    return Universe.saveDetails(universe.getUniverseUUID(), updater, false);
  }

  public static Universe unlockUniverse(Universe universe) {
    UniverseUpdater updater =
        u -> {
          UniverseDefinitionTaskParams universeDetails = u.getUniverseDetails();
          universeDetails.updateInProgress = false;
          universeDetails.updateSucceeded = true;
          u.setUniverseDetails(universeDetails);
        };
    return Universe.saveDetails(universe.getUniverseUUID(), updater, false);
  }

  public static void validateUniverseOwnershipAndNotDetached(
      Universe universe,
      ConfigHelper configHelper,
      YsqlQueryExecutor ysqlQueryExecutor,
      RuntimeConfGetter confGetter) {
    // Skip ownership validation if attach/detach feature is not enabled
    boolean attachDetachEnabled = confGetter.getGlobalConf(GlobalConfKeys.attachDetachEnabled);
    if (!attachDetachEnabled) {
      log.debug(
          "Skipping ownership validation for universe {} (attach/detach feature not enabled)",
          universe.getName());
      return;
    }

    UniverseDefinitionTaskParams.Cluster primaryCluster =
        universe.getUniverseDetails().getPrimaryCluster();
    if (primaryCluster == null || primaryCluster.userIntent == null) {
      log.warn(
          "Skipping ownership validation for universe {} due to missing primary cluster or user"
              + " intent",
          universe.getName());
      return;
    }

    UniverseDefinitionTaskParams.UserIntent primaryIntent = primaryCluster.userIntent;

    // Skip ownership validation for older DB versions that don't support attach/detach
    String dbVersion = primaryIntent.ybSoftwareVersion;
    if (dbVersion == null
        || compareYBVersions(
                dbVersion, "2024.2.0.0-b1", "2.23.1.0-b29", true /* suppressFormatError */)
            < 0) {
      log.debug(
          "Skipping ownership validation for universe {} with DB version {} (older than minimum"
              + " required for attach/detach)",
          universe.getName(),
          dbVersion);
      return;
    }

    if (universe.getUniverseDetails().universeDetached) {
      throw new PlatformServiceException(
          BAD_REQUEST,
          String.format(
              "Universe %s is detached. Operations are not allowed on detached universes.",
              universe.getName()));
    }

    if (!isUniverseOwner(universe, configHelper, ysqlQueryExecutor, confGetter)) {
      throw new PlatformServiceException(
          BAD_REQUEST,
          String.format(
              "Universe belongs to different YugabyteDB Anywhere instance. "
                  + "Please delete the metadata from this YBA instance."));
    }
  }

  public static boolean isUniverseOwner(
      Universe universe,
      ConfigHelper configHelper,
      YsqlQueryExecutor ysqlQueryExecutor,
      RuntimeConfGetter confGetter) {

    UUID currentYwUuid = configHelper.getYugawareUUID();

    if (currentYwUuid == null) {
      throw new PlatformServiceException(
          INTERNAL_SERVER_ERROR, "Current YugabyteDB Anywhere UUID not found");
    }

    UUID storedYwUuid = getStoredYwUuid(universe, ysqlQueryExecutor, confGetter);

    // If we cannot retrieve ownership info (e.g., YCQL-only universe), skip validation
    if (storedYwUuid == null) {
      log.debug(
          "Cannot determine ownership for universe {} (YSQL not available), assuming owned",
          universe.getName());
      return true;
    }

    // If stored YW UUID is DETACHED_UNIVERSE_UUID, the universe is orphaned and operations should
    // not be allowed
    if (storedYwUuid.equals(AttachDetachSpec.DETACHED_UNIVERSE_UUID)) {
      throw new PlatformServiceException(
          BAD_REQUEST,
          String.format(
              "Universe %s has no owner. Operations are not allowed on orphaned universes.",
              universe.getName()));
    }
    return currentYwUuid.equals(storedYwUuid);
  }

  public static UUID getStoredYwUuid(
      Universe universe, YsqlQueryExecutor ysqlQueryExecutor, RuntimeConfGetter confGetter) {
    try {
      YsqlQueryExecutor.ConsistencyInfoResp consistencyInfo =
          ysqlQueryExecutor.getConsistencyInfo(universe);
      // Return null if consistency info could not be retrieved (e.g., YCQL-only universe)
      if (consistencyInfo == null) {
        log.debug(
            "Could not retrieve consistency info for universe {} (likely YSQL is not enabled)",
            universe.getName());
        return null;
      }
      return consistencyInfo.getYwUUID();
    } catch (Exception e) {
      log.error("Failed to query YW UUID for universe {}: {}", universe.getName(), e);
      throw new PlatformServiceException(
          INTERNAL_SERVER_ERROR,
          String.format(
              "Error querying YW UUID for universe %s: %s", universe.getName(), e.getMessage()));
    }
  }

  public static boolean isAddressReachable(String host, int port) {
    try (Socket socket = new Socket()) {
      socket.connect(new InetSocketAddress(host, port), 3000);
      return true;
    } catch (IOException e) {
    }
    return false;
  }

  public static long getExponentialBackoffDelayMs(
      long initialDelayMs, long maxDelayMs, int iterationNumber) {
    double multiplier = 2.0;
    long delay =
        (long) (initialDelayMs * Math.pow(multiplier, iterationNumber) + Math.random() * 1000);
    if (delay > maxDelayMs) {
      delay = maxDelayMs;
    }
    return delay;
  }

  public static Provider getProviderForNode(NodeDetails nodeDetails, Universe universe) {
    return getProviderForNode(nodeDetails, universe.getCluster(nodeDetails.placementUuid));
  }

  public static Provider getProviderForNode(NodeDetails nodeDetails, Cluster cluster) {
    if (!cluster.userIntent.isMulticloudSupport()) {
      return cluster
          .getProviderOfNodeOutsidePlacement(nodeDetails)
          .orElseGet(() -> getSingleProvider(cluster));
    }
    return Provider.getOrBadRequest(cluster.getProviderUUIDForNode(nodeDetails));
  }

  public static Provider getProviderByAz(UUID azUuid) {
    return AvailabilityZone.getOrBadRequest(azUuid).getProvider();
  }

  public static Map<UUID, List<NodeDetails>> splitTserversByProviders(Universe universe) {
    Map<UUID, List<NodeDetails>> byProvider = new HashMap<>();
    for (NodeDetails nodeDetails : universe.getTServers()) {
      Cluster cluster = universe.getCluster(nodeDetails.placementUuid);
      UUID providerUUID = cluster.getProviderUUIDForNode(nodeDetails);
      List<NodeDetails> lst = byProvider.getOrDefault(providerUUID, new ArrayList<>());
      lst.add(nodeDetails);
      byProvider.put(providerUUID, lst);
    }
    return byProvider;
  }

  /**
   * Gets the path to "yb-data/" folder on the node (Ex: "/mnt/d0", "/mnt/disk0")
   *
   * @param universe
   * @param node
   * @param config
   * @return the path to "yb-data/" folder on the node
   */
  public static String getDataDirectoryPath(Universe universe, NodeDetails node, Config config) {
    Provider provider = Util.getProviderForNode(node, universe);
    Cluster cluster = universe.getCluster(node.placementUuid);
    return getDataDirectoryPath(provider, cluster.userIntent, node, config);
  }

  /**
   * Gets the path to "yb-data/" folder on the node (Ex: "/mnt/d0", "/mnt/disk0")
   *
   * @param provider
   * @param userIntent
   * @param node
   * @param config
   * @return the path to "yb-data/" folder on the node
   */
  public static String getDataDirectoryPath(
      Provider provider, UserIntent userIntent, NodeDetails node, Config config) {
    String dataDirPath = config.getString("yb.support_bundle.default_mount_point_prefix") + "0";
    if (provider.getCloudCode() == CloudType.onprem) {
      // On prem universes:
      // Onprem universes have to specify the mount points for the volumes at the time of provider
      // creation itself.
      // This is stored at universe.cluster.userIntent.deviceInfo.mountPoints
      try {
        String mountPoints = userIntent.evaluateDeviceInfoForNode(node).mountPoints;
        dataDirPath = mountPoints.split(",")[0];
      } catch (Exception e) {
        log.error(String.format("On prem invalid mount points. Defaulting to %s", dataDirPath), e);
      }
    } else if (provider.getCloudCode() == CloudType.kubernetes) {
      // Kubernetes universes:
      // K8s universes have a default mount path "/mnt/diskX" with X = {0, 1, 2...} based on number
      // of volumes
      // This is specified in the charts repo:
      // https://github.com/yugabyte/charts/blob/master/stable/yugabyte/templates/service.yaml
      String mountPoint = config.getString("yb.support_bundle.k8s_mount_point_prefix");
      dataDirPath = mountPoint + "0";
    } else {
      // Other provider based universes:
      // Providers like GCP, AWS have the mountPath stored in the instance types for the most part.
      // Some instance types don't have mountPath initialized. In such cases, we default to
      // "/mnt/d0"
      try {
        String nodeInstanceType = node.cloudInfo.instance_type;
        InstanceType instanceType =
            InstanceType.getOrBadRequest(provider.getUuid(), nodeInstanceType);
        List<VolumeDetails> volumeDetailsList =
            instanceType.getInstanceTypeDetails().volumeDetailsList;
        if (CollectionUtils.isNotEmpty(volumeDetailsList)) {
          dataDirPath = volumeDetailsList.get(0).mountPath;
        } else {
          log.info("Mount point is not defined. Defaulting to {}", dataDirPath);
        }
      } catch (Exception e) {
        log.error(String.format("Could not get mount points. Defaulting to %s", dataDirPath), e);
      }
    }
    return dataDirPath;
  }

  public static String extractRegexValue(String input, String patternStr) {
    Pattern pattern = Pattern.compile(patternStr);
    Matcher matcher = pattern.matcher(input);
    if (matcher.find()) {
      return matcher.group(1);
    }
    return null;
  }

  public static boolean isIpAddress(String maybeIp) {
    InetAddressValidator ipValidator = InetAddressValidator.getInstance();
    return ipValidator.isValidInet4Address(maybeIp) || ipValidator.isValidInet6Address(maybeIp);
  }

  private static final String RANDOM_PASSWORD_CHARS =
      "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789";

  private static final SecureRandom RANDOM_PASSWORD_SOURCE = new SecureRandom();

  /**
   * A random password that meets the default password policy: 16 letters and digits plus a special
   * character, a lower and an upper case letter and a digit, in random order. Decoding random bytes
   * as UTF-8 instead produced the default disallowed character (`) in about 6% of passwords.
   */
  public static String getRandomPassword() {
    List<String> chars = new ArrayList<>();
    for (int i = 0; i < 16; i++) {
      chars.add(randomCharOf(RANDOM_PASSWORD_CHARS));
    }
    // One of each kind the password policy requires.
    chars.add(
        SPECIAL_CHARACTERS_STRING_LIST.get(
            RANDOM_PASSWORD_SOURCE.nextInt(SPECIAL_CHARACTERS_STRING_LIST.size())));
    chars.add(randomCharOf("abcdefghijklmnopqrstuvwxyz"));
    chars.add(randomCharOf("ABCDEFGHIJKLMNOPQRSTUVWXYZ"));
    chars.add(randomCharOf("0123456789"));
    Collections.shuffle(chars, RANDOM_PASSWORD_SOURCE);
    return String.join("", chars);
  }

  private static String randomCharOf(String alphabet) {
    return String.valueOf(alphabet.charAt(RANDOM_PASSWORD_SOURCE.nextInt(alphabet.length())));
  }

  /**
   * Validate url string and get URL object
   *
   * @param url
   * @param defaultHttpScheme
   * @return
   */
  public static URL validateAndGetURL(String url, boolean defaultHttpScheme) {
    String urlString = url;
    if (!urlString.startsWith(HTTP_SCHEME) && !urlString.startsWith(HTTPS_SCHEME)) {
      urlString = (defaultHttpScheme ? HTTP_SCHEME : HTTPS_SCHEME) + urlString;
    }
    try {
      URL urlInstance = new URL(urlString);
      if (StringUtils.isBlank(urlInstance.getHost())) {
        throw new RuntimeException("Malformed URL: " + urlString);
      }
      return urlInstance;
    } catch (MalformedURLException e) {
      throw new RuntimeException("Malformed URL: " + urlString);
    }
  }

  public static UUID retreiveImageBundleUUID(
      Architecture arch, UserIntent userIntent, Provider provider) {
    UUID imageBundleUUID = userIntent.getImageBundleUUIDForProvider(provider.getUuid());
    if (imageBundleUUID == null && provider.getUuid() != null) {
      List<ImageBundle> bundles = ImageBundle.getDefaultForProvider(provider.getUuid());
      if (bundles.size() > 0) {
        ImageBundle bundle = ImageBundleUtil.getDefaultBundleForUniverse(arch, bundles);
        if (bundle != null) {
          imageBundleUUID = bundle.getUuid();
        }
      }
    }

    return imageBundleUUID;
  }

  /**
   * Get a new JsonNode where each leaf node's value is replaced with an object containing jsonPath
   * to that node and its value.
   *
   * <p>Example:
   *
   * <pre>
   * {
   *   "zones": ["az-1"]
   * }
   * </pre>
   *
   * Gets modified to:
   *
   * <pre>
   * {
   *   "zones": [
   *     {
   *       "jsonPath": "$.zones[0]",
   *       "value": "az-1"
   *     }
   *   ]
   * }
   * </pre>
   *
   * @param node The JsonNode to be processed.
   * @return A new JsonNode with original JsonNode's leaf nodes replaced.
   */
  public static JsonNode addJsonPathToLeafNodes(JsonNode node) {
    return addJsonPathToLeafNodesInternal("$", node.deepCopy());
  }

  private static JsonNode addJsonPathToLeafNodesInternal(String path, JsonNode node) {
    if (node.isValueNode()) {
      return Json.newObject().put("jsonPath", path).set("value", node);
    }
    if (node.isArray()) {
      for (int index = 0; index < node.size(); index++) {
        String elementPath = path + "[" + index + "]";
        ((ArrayNode) node).set(index, addJsonPathToLeafNodesInternal(elementPath, node.get(index)));
      }
    }
    if (node.isObject()) {
      for (Iterator<Map.Entry<String, JsonNode>> it = node.fields(); it.hasNext(); ) {
        Map.Entry<String, JsonNode> field = it.next();
        String fieldPath = path + "." + field.getKey();
        ((ObjectNode) node)
            .set(field.getKey(), addJsonPathToLeafNodesInternal(fieldPath, field.getValue()));
      }
    }
    return node;
  }

  /**
   * Transforms the values (non-map, non-collection) in a nested map of string to objects.
   *
   * @param map the given map.
   * @param valueTransformer the transformer for a value.
   * @return the transformed map.
   */
  @SuppressWarnings("unchecked")
  public static Map<String, ?> transformMap(
      Map<String, ?> map, Function<Object, Object> valueTransformer) {
    Map<String, Object> clone = new HashMap<>();
    for (Map.Entry<String, ?> entry : map.entrySet()) {
      if (entry.getValue() instanceof Map) {
        clone.put(
            entry.getKey(), transformMap((Map<String, ?>) entry.getValue(), valueTransformer));
      } else if (entry.getValue() instanceof Collection) {
        clone.put(
            entry.getKey(),
            transformCollection((Collection<?>) entry.getValue(), valueTransformer));
      } else {
        Object out = valueTransformer.apply(entry.getValue());
        if (out != null) {
          clone.put(entry.getKey(), out);
        }
      }
    }
    return clone;
  }

  /**
   * Transforms the values (non-map, non-collection) in a nested collection of objects.
   *
   * @param collection the given collection.
   * @param valueTransformer the transformer for a value.
   * @return the transformed collection.
   */
  @SuppressWarnings("unchecked")
  public static Collection<?> transformCollection(
      Collection<?> collection, Function<Object, Object> valueTransformer) {
    Collection<Object> clone =
        (collection instanceof Set)
            ? new HashSet<>(collection.size())
            : new ArrayList<>(collection.size());
    for (Object elem : collection) {
      if (elem instanceof Map) {
        clone.add(transformMap((Map<String, ?>) elem, valueTransformer));
      } else if (elem instanceof Collection) {
        clone.add(transformCollection((List<?>) elem, valueTransformer));
      } else {
        Object out = valueTransformer.apply(elem);
        if (out != null) {
          clone.add(out);
        }
      }
    }
    return clone;
  }

  public static <T> Predicate<T> not(Predicate<T> t) {
    return t.negate();
  }

  public static <T> T doWithCorrelationId(
      @Nullable String correlationId, Function<String, T> function) {
    Map<String, String> originalContext = MDC.getCopyOfContextMap();
    try {
      String corrId = correlationId;
      if (StringUtils.isEmpty(corrId)) {
        corrId = UUID.randomUUID().toString();
      }
      Map<String, String> context = MDC.getCopyOfContextMap();
      if (context == null) {
        context = new HashMap<>();
      }
      context.put(LogUtil.CORRELATION_ID, corrId);
      MDC.setContextMap(context);
      return function.apply(corrId);
    } finally {
      if (MapUtils.isEmpty(originalContext)) {
        MDC.clear();
      } else {
        MDC.setContextMap(originalContext);
      }
    }
  }

  public static <T> T doWithCorrelationId(Function<String, T> function) {
    return doWithCorrelationId(null, function);
  }

  public static String getPostgresCompatiblePassword() {
    return RandomStringUtils.secureStrong()
        .next(POSTGRES_PASSWORD_LENGTH, POSTGRES_PASSWORD_ALLOWED_CHARS);
  }

  public static void writeRestoreTaskInfo(CustomerTask customerTask, TaskInfo taskInfo) {
    try {
      Path restoreTaskInfoPath =
          Paths.get(AppConfigHelper.getStoragePath(), RESTORE_BACKUP_TASK_FILE);
      Path restoreCustomerTaskPath =
          Paths.get(AppConfigHelper.getStoragePath(), RESTORE_BACKUP_CUSTOMER_TASK_FILE);
      Files.deleteIfExists(restoreTaskInfoPath);
      Files.deleteIfExists(restoreCustomerTaskPath);
      Json.mapper().writeValue(restoreTaskInfoPath.toFile(), taskInfo);
      Json.mapper().writeValue(restoreCustomerTaskPath.toFile(), customerTask);
    } catch (IOException e) {
      log.warn("Could not write restore task info, will not show up in task info.");
    }
  }

  // True on the first start after a YBA restore, until CustomerTaskManager.handleRestoreTask
  // deletes the files.
  public static boolean restoreTaskInfoExists() {
    return Files.exists(Paths.get(AppConfigHelper.getStoragePath(), RESTORE_BACKUP_TASK_FILE))
        && Files.exists(
            Paths.get(AppConfigHelper.getStoragePath(), RESTORE_BACKUP_CUSTOMER_TASK_FILE));
  }

  // Helper method to throw unchecked exception.
  public static URL toURL(String addr) {
    try {
      return new URL(addr);
    } catch (MalformedURLException e) {
      log.error("URL is malformed: {}", e.getMessage());
      throw new IllegalArgumentException(e);
    }
  }

  // Waits for DB connection to be established with retry mechanism.
  public static void waitForDBConnection(int retryLimit) {
    int count = 1;
    while (true) {
      try {
        DB.sqlQuery("SELECT 1").findOneOrEmpty();
        log.info("DB connection is established after {} attempts", count);
        break;
      } catch (PersistenceException pe) {
        if (count > retryLimit) {
          log.error("DB connection could not be established after {} attempts", count, pe);
          throw pe;
        }
        String errMsg = pe.getMessage();
        if (errMsg == null || !errMsg.contains("Connection is closed")) {
          log.error("DB connection could not be established due to unexpected error", pe);
          throw pe;
        }
        count++;
        log.info("Waiting for DB to connection - {} attempts...", count);
        try {
          Thread.sleep(100);
        } catch (InterruptedException ignored) {
          Thread.currentThread().interrupt();
        }
      }
    }
  }

  public static void validateSpecificationsIfPresent(
      boolean isDedicatedNodes,
      List<UniverseDefinitionTaskParams.ProviderSpecification> specs,
      boolean isPartialUpdate) {
    if (specs != null) {
      for (UniverseDefinitionTaskParams.ProviderSpecification spec : specs) {
        if (spec == null) {
          throw new PlatformServiceException(BAD_REQUEST, "Found null specification");
        }
        spec.validate(isDedicatedNodes, isPartialUpdate);
      }
    }
  }

  public static List<String> getCheckProcessStatusCommand(String user, String processName) {
    return ImmutableList.<String>builder()
        .add("pgrep")
        .add("-xlu")
        .add(user)
        .add(processName)
        .add("2>/dev/null")
        .add("||")
        .add("systemctl")
        .add("--user")
        .add("is-enabled")
        .add(processName)
        .add("2>/dev/null")
        .add("||")
        .add("systemctl")
        .add("is-enabled")
        .add(processName)
        .add("2>/dev/null")
        .add("||")
        .add("true")
        .build();
  }

  /**
   * Return a minimal instance details for logging.
   *
   * @param instances
   * @return the filtered instance details.
   */
  public static List<Map<String, JsonNode>> filterInstanceDetailsForLogging(
      List<Map<String, JsonNode>> instances) {
    return instances.stream()
        .map(
            m ->
                m.entrySet().stream()
                    .filter(e -> e.getValue() != null && !e.getValue().isNull())
                    .filter(e -> FILTERED_INSTANCE_KEYS_FOR_LOGGING.contains(e.getKey()))
                    .collect(Collectors.toMap(Map.Entry::getKey, Map.Entry::getValue)))
        .collect(Collectors.toList());
  }

  /**
   * Check if childPath is the same as parentPath or a descendant of parentPath.
   *
   * @param parentPath the parent path
   * @param childPath the child path
   * @return
   */
  public static boolean isPathSameOrDescendant(String parentPath, String childPath) {
    // Normalize to remove redundant elements like "." and ".."
    Path normalizedParent = Paths.get(parentPath).toAbsolutePath().normalize();
    Path normalizedChild = Paths.get(childPath).toAbsolutePath().normalize();
    return normalizedChild.startsWith(normalizedParent) || normalizedChild.equals(normalizedParent);
  }

  public static class TaskParamsUpdater {
    private final UniverseDefinitionTaskParams taskParams;

    private Map<String, SetMultimap<Object, UUID>> valuesTracker = new HashMap<>();

    public TaskParamsUpdater(UniverseDefinitionTaskParams taskParams) {
      this.taskParams = taskParams;
    }

    public void setYbcEnabled(Provider p, boolean value) {
      verifyValues("Ybc enabled", p, value);
      taskParams.setEnableYbc(value);
    }

    public void setInstallNodeExporter(Provider p, boolean value) {
      verifyValues("Install node exporter", p, value);
      taskParams.extraDependencies.installNodeExporter = value;
    }

    public void setNodeExporterPort(Provider p, Integer nodeExporterPort) {
      verifyValues("Node exporter port", p, nodeExporterPort);
      taskParams.communicationPorts.nodeExporterPort = nodeExporterPort;
      if (taskParams.nodeDetailsSet != null) {
        for (NodeDetails node : taskParams.nodeDetailsSet) {
          node.nodeExporterPort = nodeExporterPort;
        }
      }
    }

    public void setNodeExporterUser(Provider p, String user) {
      verifyValues("Node exporter user", p, user);
      taskParams.nodeExporterUser = user;
    }

    public void setArch(Provider p, Architecture arch) {
      verifyValues("Architecture", p, arch);
      taskParams.arch = arch;
    }

    public void setOtelPort(Provider provider, int otelPort) {
      verifyValues("Otel collector port", provider, otelPort);
      taskParams.communicationPorts.otelCollectorMetricsPort = otelPort;
      if (taskParams.nodeDetailsSet != null) {
        for (NodeDetails nodeDetails : taskParams.nodeDetailsSet) {
          nodeDetails.otelCollectorMetricsPort = otelPort;
        }
      }
    }

    public void setOtelCollectorEnabled(Provider provider, boolean value) {
      verifyValues("Otel collector enabled", provider, value);
      taskParams.otelCollectorEnabled = value;
    }

    private void verifyValues(String property, Provider p, Object value) {
      SetMultimap<Object, UUID> mmap =
          valuesTracker.computeIfAbsent(property, (x) -> HashMultimap.create());
      mmap.put(value, p.getUuid());
      if (mmap.keySet().size() > 1) {
        List<String> list =
            mmap.entries().stream()
                .map(e -> e.getValue().toString() + " has " + e.getKey())
                .collect(Collectors.toList());
        throw new PlatformServiceException(
            BAD_REQUEST,
            String.format("Found discrepancy between values for %s: %s ", property, list));
      }
    }
  }

  /**
   * Find the diff between the given universe details and the database universe details.
   *
   * @param universe the universe.
   * @return the diff between the current and the DB universe details. Null if they are same.
   */
  public static JsonNode findDiffJsonNode(Universe universe) {
    // Get the database universe details.
    UniverseDefinitionTaskParams dbTaskParams =
        Universe.getOrBadRequest(universe.getUniverseUUID()).getUniverseDetails();
    dbTaskParams.sequenceNumber = universe.getUniverseDetails().sequenceNumber;
    JsonNode deltaTree =
        DeltaEvaluator.buildDeltaJsonTree(
            universe.getUniverseDetails(), dbTaskParams, new NodeDetailsArrayComparator());
    return DeltaEvaluator.generateOnlyDelta(deltaTree);
  }

  public static List<String> getMountPoints(DeviceInfo deviceInfo) {
    if (deviceInfo.mountPoints != null) {
      return Arrays.asList(deviceInfo.mountPoints.split(","));
    } else {
      return IntStream.range(0, deviceInfo.numVolumes)
          .boxed()
          .map(i -> "/mnt/d" + i)
          .collect(Collectors.toList());
    }
  }

  public static Map<String, String> parseFstabPathToUUID(String fstabContents) {
    Map<String, String> pathToUUID = new HashMap<>();
    if (StringUtils.isBlank(fstabContents)) {
      return pathToUUID;
    }
    for (String line : fstabContents.split("\\R")) {
      String trimmed = line.trim();
      if (trimmed.isEmpty() || trimmed.startsWith("#")) {
        continue;
      }
      Matcher m = FSTAB_UUID_LINE.matcher(trimmed);
      if (m.find()) {
        pathToUUID.put(m.group(2), m.group(1));
      }
    }
    return pathToUUID;
  }

  /**
   * Creates a provider initializer for userIntent which should already have some reference to some
   * provider (for multicloud case that could be different provider)
   *
   * @param userIntent
   * @param providerUUID
   * @return
   */
  public static ProviderInitializer providerInitializerForExistingIntent(
      UserIntent userIntent, UUID providerUUID) {
    if (userIntent.isMulticloudSupport()) {
      return new SpecificationProviderInitializer(userIntent, providerUUID);
    } else {
      if (userIntent.provider == null
          || !Objects.equals(userIntent.provider, providerUUID.toString())) {
        throw new IllegalStateException(
            "UserIntent already has a provider different from "
                + "provided one: "
                + userIntent.provider
                + " vs "
                + providerUUID);
      }
      return new IntentProviderInitializer(userIntent, providerUUID);
    }
  }

  /**
   * Creates a provider initializer for an empty userIntent.
   *
   * @param providerUUID
   * @param userIntent
   * @param confGetter
   * @return
   */
  public static ProviderInitializer newProviderInitializer(
      UserIntent userIntent, UUID providerUUID, CloudType cloudType, RuntimeConfGetter confGetter) {
    if (userIntent.provider != null
        || CollectionUtils.isNotEmpty(userIntent.providerSpecifications)) {
      throw new IllegalStateException("Expected userIntent to have no provider references");
    }
    if (isMulticloudEnabled(confGetter, cloudType)) {
      return new SpecificationProviderInitializer(userIntent, providerUUID)
          .setProviderType(cloudType);
    }
    return new IntentProviderInitializer(userIntent, providerUUID).setProviderType(cloudType);
  }

  /**
   * Kubernetes clusters stay on a single provider, so they never get provider specifications. Nor
   * does a cluster whose type isn't known, since a specification can't be built for it.
   */
  public static boolean supportsProviderSpecifications(CloudType cloudType) {
    return cloudType != null && cloudType != CloudType.kubernetes && cloudType != CloudType.unknown;
  }

  public static boolean isMulticloudEnabled(RuntimeConfGetter confGetter, CloudType cloudType) {
    if (!supportsProviderSpecifications(cloudType)) {
      return false;
    }
    if (confGetter == null) { // Tests
      return false;
    }
    return confGetter.getGlobalConf(GlobalConfKeys.multicloudEnabled);
  }

  public static NodeDetails findByName(Collection<NodeDetails> nodes, String nodeName) {
    if (nodeName == null || nodes == null) {
      return null;
    }
    return nodes.stream().filter(n -> n.nodeName.equals(nodeName)).findFirst().orElse(null);
  }

  // Postgres reports the referencing (child) table for an FK violation on delete.
  public static String getReferencingTable(DataIntegrityException e) {
    for (Throwable t = e; t != null; t = t.getCause()) {
      if (t instanceof PSQLException) {
        PSQLException pe = (PSQLException) t;
        ServerErrorMessage msg = pe.getServerErrorMessage();
        if (PSQLState.FOREIGN_KEY_VIOLATION.getState().equals(pe.getSQLState()) && msg != null) {
          return msg.getTable();
        }
      }
    }
    return null;
  }

  /** Checks if any cluster of the universe uses providerSpecifications. */
  public static boolean isMulticloud(Universe universe) {
    return universe.getUniverseDetails().clusters.stream()
        .anyMatch(c -> c.userIntent.isMulticloudSupport());
  }

  public static Set<UUID> getMulticloudClusterUUIDs(Universe universe) {
    return getMulticloudClusterUUIDs(universe.getUniverseDetails());
  }

  public static Set<UUID> getMulticloudClusterUUIDs(UniverseDefinitionTaskParams details) {
    return details.clusters.stream()
        .filter(c -> c.userIntent.isMulticloudSupport())
        .map(c -> c.uuid)
        .collect(Collectors.toSet());
  }

  /**
   * Accepts the UUIDs of the clusters stored with provider specifications in {@code stored}.
   * Deciding per cluster keeps a cluster on the old fields from being converted only because
   * another cluster of the universe has specifications. A cluster the universe doesn't have yet
   * follows the stored primary: a v1 client builds a new read replica from a copy of the primary's
   * userIntent and can't send it provider specifications of its own, so it is stored the way the
   * primary is. A read replica added through v2 can differ from its primary.
   */
  public static Predicate<UUID> isStoredWithProviderSpecifications(
      UniverseDefinitionTaskParams stored) {
    Set<UUID> multicloudClusters = getMulticloudClusterUUIDs(stored);
    Set<UUID> storedClusters =
        stored.clusters.stream().map(c -> c.uuid).collect(Collectors.toSet());
    Cluster primary = stored.getPrimaryCluster();
    boolean newClustersConvert = primary != null && primary.userIntent.isMulticloudSupport();
    return uuid ->
        multicloudClusters.contains(uuid)
            || (newClustersConvert && (uuid == null || !storedClusters.contains(uuid)));
  }

  // For backward compatibility we need to choose single provider deterministically.
  public static UUID getDefaultProviderUUID(Universe universe) {
    return getDefaultProviderUUID(universe.getUniverseDetails());
  }

  // For backward compatibility we need to choose single provider deterministically.
  public static UUID getDefaultProviderUUID(UniverseDefinitionTaskParams taskParams) {
    return getDefaultProviderUUID(taskParams.getPrimaryCluster());
  }

  // For backward compatibility we need to choose single provider deterministically.
  public static UUID getDefaultProviderUUID(Cluster cluster) {
    return cluster.userIntent.getAllProviderUUIDs().stream().sorted().findFirst().get();
  }
}
