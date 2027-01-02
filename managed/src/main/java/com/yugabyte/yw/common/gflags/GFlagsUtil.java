// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.common.gflags;

import static com.yugabyte.yw.common.Util.GFLAG_GROUPS_PREVIEW_VERSION;
import static com.yugabyte.yw.common.Util.GFLAG_GROUPS_STABLE_VERSION;
import static com.yugabyte.yw.common.Util.getDataDirectoryPath;
import static com.yugabyte.yw.common.Util.isIpAddress;
import static play.mvc.Http.Status.BAD_REQUEST;
import static play.mvc.Http.Status.INTERNAL_SERVER_ERROR;

import com.fasterxml.jackson.databind.JsonNode;
import com.google.common.collect.ImmutableList;
import com.google.common.collect.ImmutableMap;
import com.google.common.collect.ImmutableSet;
import com.typesafe.config.Config;
import com.yugabyte.yw.commissioner.Common;
import com.yugabyte.yw.commissioner.Common.CloudType;
import com.yugabyte.yw.commissioner.tasks.KubernetesTaskBase;
import com.yugabyte.yw.commissioner.tasks.UniverseTaskBase;
import com.yugabyte.yw.commissioner.tasks.UniverseTaskBase.ServerType;
import com.yugabyte.yw.commissioner.tasks.XClusterConfigTaskBase;
import com.yugabyte.yw.commissioner.tasks.subtasks.AnsibleConfigureServers;
import com.yugabyte.yw.common.CallHomeManager;
import com.yugabyte.yw.common.KubernetesOverridesRedactor;
import com.yugabyte.yw.common.NodeUIApiHelper;
import com.yugabyte.yw.common.NodeUniverseContext;
import com.yugabyte.yw.common.NodeUniverseManager;
import com.yugabyte.yw.common.PlatformServiceException;
import com.yugabyte.yw.common.RedactingService;
import com.yugabyte.yw.common.ShellProcessContext;
import com.yugabyte.yw.common.ShellResponse;
import com.yugabyte.yw.common.Util;
import com.yugabyte.yw.common.certmgmt.CertificateHelper;
import com.yugabyte.yw.common.certmgmt.EncryptionInTransitUtil;
import com.yugabyte.yw.common.config.CustomerConfKeys;
import com.yugabyte.yw.common.config.GlobalConfKeys;
import com.yugabyte.yw.common.config.ProviderConfKeys;
import com.yugabyte.yw.common.config.RuntimeConfGetter;
import com.yugabyte.yw.common.config.UniverseConfKeys;
import com.yugabyte.yw.common.gflags.GFlagGroup.GroupName;
import com.yugabyte.yw.common.gflags.SpecificGFlags.PerProcessFlags;
import com.yugabyte.yw.common.helm.HelmUtils;
import com.yugabyte.yw.common.inject.StaticInjectorHolder;
import com.yugabyte.yw.common.utils.FileUtils;
import com.yugabyte.yw.common.utils.ManagedLoadBalancerUtil;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams.Cluster;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams.UserIntent;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams.UserIntent.MultiTenancyConfig;
import com.yugabyte.yw.models.AvailabilityZone;
import com.yugabyte.yw.models.Customer;
import com.yugabyte.yw.models.Provider;
import com.yugabyte.yw.models.Schedule;
import com.yugabyte.yw.models.Universe;
import com.yugabyte.yw.models.helpers.CommonUtils;
import com.yugabyte.yw.models.helpers.NodeDetails;
import com.yugabyte.yw.models.helpers.PlacementInfo;
import com.yugabyte.yw.models.helpers.UpgradeDetails;
import com.yugabyte.yw.models.helpers.exporters.audit.AuditLogConfig;
import com.yugabyte.yw.models.helpers.exporters.audit.YCQLAuditConfig;
import com.yugabyte.yw.models.helpers.exporters.audit.YSQLAuditConfig;
import com.yugabyte.yw.models.helpers.exporters.query.QueryLogConfig;
import com.yugabyte.yw.models.helpers.exporters.query.YSQLQueryLogConfig;
import java.io.IOException;
import java.io.StringReader;
import java.io.StringWriter;
import java.io.UncheckedIOException;
import java.net.URI;
import java.net.URISyntaxException;
import java.nio.file.Files;
import java.nio.file.Path;
import java.nio.file.Paths;
import java.security.NoSuchAlgorithmException;
import java.time.Duration;
import java.util.*;
import java.util.concurrent.atomic.AtomicBoolean;
import java.util.function.BiConsumer;
import java.util.function.Function;
import java.util.regex.Matcher;
import java.util.regex.Pattern;
import java.util.stream.Collectors;
import javax.annotation.Nullable;
import javax.validation.constraints.NotNull;
import lombok.extern.slf4j.Slf4j;
import org.apache.commons.collections4.CollectionUtils;
import org.apache.commons.collections4.MapUtils;
import org.apache.commons.csv.CSVFormat;
import org.apache.commons.csv.CSVParser;
import org.apache.commons.csv.CSVPrinter;
import org.apache.commons.csv.CSVRecord;
import org.apache.commons.lang3.StringUtils;
import org.slf4j.Logger;
import org.slf4j.LoggerFactory;

@Slf4j
public class GFlagsUtil {
  private static final Logger LOG = LoggerFactory.getLogger(GFlagsUtil.class);

  // This is not the full path to the cgroup. That is determined by ansible, allowing seamless
  // handling of both cgroup v1 and v2.
  public static final String YSQL_CGROUP_PATH = "ysql";

  private static final String DEFAULT_MAX_MEMORY_USAGE_RATIO_FOR_DEDICATED = "0.9";
  private static final int DEFAULT_LOAD_BALANCER_INITIAL_DELAY_SECS = 480;

  public static final String DEFAULT_MEMORY_LIMIT_TO_RAM_RATIO =
      "default_memory_limit_to_ram_ratio";
  public static final String TRANSACTION_TABLE_NUM_TABLETS = "transaction_table_num_tablets";
  public static final String ENABLE_YSQL = "enable_ysql";
  public static final String YSQL_ENABLE_AUTH = "ysql_enable_auth";
  public static final String ENABLE_YSQL_CONN_MGR = "enable_ysql_conn_mgr";
  public static final String YSQL_CONN_MGR_PORT = "ysql_conn_mgr_port";
  public static final String START_CQL_PROXY = "start_cql_proxy";
  public static final String USE_CASSANDRA_AUTHENTICATION = "use_cassandra_authentication";
  public static final String USE_NODE_TO_NODE_ENCRYPTION = "use_node_to_node_encryption";
  public static final String USE_CLIENT_TO_SERVER_ENCRYPTION = "use_client_to_server_encryption";
  public static final String START_REDIS_PROXY = "start_redis_proxy";

  public static final String VERIFY_SERVER_ENDPOINT_GFLAG = "verify_server_endpoint";
  public static final String PLACEMENT_CLOUD = "placement_cloud";
  public static final String PLACEMENT_REGION = "placement_region";
  public static final String PLACEMENT_ZONE = "placement_zone";
  public static final String MAX_LOG_SIZE = "max_log_size";
  public static final String UNDEFOK = "undefok";
  public static final String METRIC_NODE_NAME = "metric_node_name";
  public static final String PLACEMENT_UUID = "placement_uuid";
  public static final String FS_DATA_DIRS = "fs_data_dirs";
  public static final String MASTER_ADDRESSES = "master_addresses";
  public static final String CLUSTER_UUID = "cluster_uuid";
  public static final String REPLICATION_FACTOR = "replication_factor";
  public static final String TXN_TABLE_WAIT_MIN_TS_COUNT = "txn_table_wait_min_ts_count";
  public static final String CALLHOME_COLLECTION_LEVEL = "callhome_collection_level";
  public static final String CALLHOME_ENABLED = "callhome_enabled";
  public static final String USE_NODE_HOSTNAME_FOR_LOCAL_TSERVER =
      "use_node_hostname_for_local_tserver";
  public static final String SERVER_BROADCAST_ADDRESSES = "server_broadcast_addresses";
  public static final String RPC_BIND_ADDRESSES = "rpc_bind_addresses";
  public static final String TSERVER_MASTER_ADDRS = "tserver_master_addrs";
  public static final String USE_PRIVATE_IP = "use_private_ip";
  public static final String WEBSERVER_PORT = "webserver_port";
  public static final String WEBSERVER_INTERFACE = "webserver_interface";
  public static final String OPENSSL_REQUIRE_FIPS = "openssl_require_fips";
  public static final String USE_CLIENT_CERTIFICATES =
      "node_to_node_encryption_use_client_certificates";
  public static final String NODE_TO_NODE_REQUIRED_UID = "node_to_node_encryption_required_uid";
  public static final String VERIFY_CLIENT_ENDPOINT = "verify_client_endpoint";
  public static final String REDIS_PROXY_BIND_ADDRESS = "redis_proxy_bind_address";
  public static final String REDIS_PROXY_WEBSERVER_PORT = "redis_proxy_webserver_port";
  public static final String POSTMASTER_CGROUP = "postmaster_cgroup";
  public static final String PSQL_PROXY_BIND_ADDRESS = "pgsql_proxy_bind_address";
  public static final String PSQL_PROXY_WEBSERVER_PORT = "pgsql_proxy_webserver_port";
  public static final String YSQL_HBA_CONF_CSV = "ysql_hba_conf_csv";
  public static final String YSQL_HBA_CONF = "ysql_hba_conf";
  public static final String YSQL_PG_CONF_CSV = "ysql_pg_conf_csv";
  public static final String YSQL_ENABLE_READ_REQUEST_CACHING = "ysql_enable_read_request_caching";
  public static final String YSQL_ENABLE_READ_COMMITTED_ISOLATION =
      "ysql_enable_read_committed_isolation";
  public static final String YB_MAJOR_VERSION_UPGRADE_COMPATIBILITY =
      "ysql_yb_major_version_upgrade_compatibility";
  public static final String CSQL_PROXY_BIND_ADDRESS = "cql_proxy_bind_address";
  public static final String CSQL_PROXY_WEBSERVER_PORT = "cql_proxy_webserver_port";
  public static final String ALLOW_INSECURE_CONNECTIONS = "allow_insecure_connections";
  public static final String CERT_NODE_FILENAME = "cert_node_filename";
  public static final String CERTS_DIR = "certs_dir";
  public static final String CERTS_FOR_CLIENT_DIR = "certs_for_client_dir";
  public static final String WEBSERVER_REDIRECT_HTTP_TO_HTTPS = "webserver_redirect_http_to_https";
  public static final String WEBSERVER_CERTIFICATE_FILE = "webserver_certificate_file";
  public static final String WEBSERVER_PRIVATE_KEY_FILE = "webserver_private_key_file";
  public static final String WEBSERVER_CA_CERTIFICATE_FILE = "webserver_ca_certificate_file";
  public static final String RAFT_HEARTBEAT_INTERVAL = "raft_heartbeat_interval_ms";
  public static final String LEADER_LEASE_DURATION_MS = "leader_lease_duration_ms";
  public static final String LEADER_FAILURE_MAX_MISSED_HEARTBEAT_PERIODS =
      "leader_failure_max_missed_heartbeat_periods";
  public static final String TRANSACTION_RPC_TIMEOUT_MS = "transaction_rpc_timeout_ms";
  public static final String LOAD_BALANCER_INITIAL_DELAY_SECS = "load_balancer_initial_delay_secs";
  public static final String TIME_SOURCE = "time_source";
  public static final String ENABLE_QOS = "enable_qos";
  public static final String QOS_MAX_DB_CPU_PERCENT = "qos_max_db_cpu_percent";
  public static final String QOS_MAX_DB_COUNT = "qos_max_db_count";

  public static final String TIMESTAMP_HISTORY_RETENTION_INTERVAL_SEC =
      "timestamp_history_retention_interval_sec";
  public static final long DEFAULT_TIMESTAMP_HISTORY_RETENTION_INTERVAL_SEC = 900L;

  public static final String YBC_LOG_SUBDIR = "/controller/logs";
  public static final String CORES_DIR_PATH = "/cores";

  public static final String K8S_MNT_PATH = "/mnt/disk0";
  public static final String K8S_YBC_DATA = "/ybc-data";
  public static final String K8S_HOME_DIR_FOR_GFLAG_OVERRIDES = "/tmp/yugabyte";
  public static final String K8S_YBC_LOG_SUBDIR = K8S_MNT_PATH + K8S_YBC_DATA + YBC_LOG_SUBDIR;
  public static final String K8S_YBC_CORES_DIR = K8S_MNT_PATH + CORES_DIR_PATH;

  public static final String TSERVER_DIR = "/tserver";
  public static final String POSTGRES_BIN_DIR = "/postgres/bin";
  public static final String TSERVER_BIN_DIR = TSERVER_DIR + "/bin";
  public static final String TSERVER_POSTGRES_BIN_DIR = TSERVER_DIR + POSTGRES_BIN_DIR;
  public static final String YB_ADMIN_PATH = TSERVER_BIN_DIR + "/yb-admin";
  public static final String YB_CTL_PATH = TSERVER_BIN_DIR + "/yb-ctl";
  public static final String YSQL_DUMP_PATH = TSERVER_POSTGRES_BIN_DIR + "/ysql_dump";
  public static final String YSQL_DUMPALL_PATH = TSERVER_POSTGRES_BIN_DIR + "/ysql_dumpall";
  public static final String YSQLSH_PATH = TSERVER_POSTGRES_BIN_DIR + "/ysqlsh";
  public static final String YCQLSH_PATH = TSERVER_BIN_DIR + "/ycqlsh";
  public static final String REDIS_CLI_PATH = TSERVER_BIN_DIR + "/redis-cli";
  public static final String YBC_MAX_CONCURRENT_UPLOADS = "max_concurrent_uploads";
  public static final String YBC_MAX_CONCURRENT_DOWNLOADS = "max_concurrent_downloads";
  public static final String YBC_PER_UPLOAD_OBJECTS = "per_upload_num_objects";
  public static final String YBC_PER_DOWNLOAD_OBJECTS = "per_download_num_objects";
  public static final String YBC_DISK_READ_BYTES_PER_SECOND = "disk_read_bytes_per_sec";
  public static final String YBC_DISK_WRITE_BYTES_PER_SECOND = "disk_write_bytes_per_sec";
  public static final String YBC_DISK_IO_REQUEST_SIZE = "disk_io_request_size_bytes";
  public static final String YBC_REQUIRE_CLIENT_CERTIFICATES = "require_client_certificates";
  public static final String YBC_LOG_FILENAME = "yb-controller-server";
  public static final String TMP_DIRECTORY = "tmp_dir";
  public static final String DEFAULT_TMP_DIRECTORY = "/tmp";
  public static final String JWKS_FILE_CONTENT_KEY = "jwks=";
  public static final String JWT_AUDIENCES = "jwt_audiences=";
  public static final String JWT_ISSUERS = "jwt_issuers=";
  public static final String JWT_MATCHING_CLAIM_KEY = "jwt_matching_claim_key=";
  public static final String JWT_JWKS_FILE_PATH = "jwt_jwks_path";
  public static final String JWT_AUTH = "jwt";
  public static final String GFLAG_REMOTE_FILES_PATH = TSERVER_DIR + "/conf/gflag_files/";
  // K8s pods keep these on the persistent volume: the container filesystem is reset on every pod
  // restart, so files under the YB home would be lost.
  public static final String K8S_GFLAG_REMOTE_FILES_PATH =
      KubernetesTaskBase.K8S_NODE_YW_DATA_DIR + "/conf/gflag_files/";
  // DB internal glag to suppress going into shell mode and delete files on master removal.
  public static final String NOTIFY_PEER_OF_REMOVAL_FROM_CLUSTER =
      "notify_peer_of_removal_from_cluster";
  public static final String MASTER_JOIN_EXISTING_UNIVERSE = "master_join_existing_universe";
  public static final String LOG_MIN_SECONDS_TO_RETAIN = "log_min_seconds_to_retain";

  public static final String ALLOWED_PREVIEW_FLAGS_CSV = "allowed_preview_flags_csv";

  public static final Set<String> GFLAGS_ALLOWED_ONLY_IN_NON_ROLLING_UPGRADE =
      ImmutableSet.of("emergency_repair_mode");

  /**
   * Gflags that the DB still reads after it replaced their default with a computed value at
   * startup. A running server must not get the default back: num_concurrent_backfills_allowed has
   * -1, which blocks every index backfill.
   */
  public static final Set<String> GFLAGS_WITH_DEFAULT_COMPUTED_AT_STARTUP =
      ImmutableSet.of(
          "heap_profile_path",
          "initial_sys_catalog_snapshot_path",
          "log_dir",
          "log_filename",
          "logbuflevel",
          "master_max_concurrent_ysql_catalog_prefetches",
          "num_concurrent_backfills_allowed",
          "tablet_overhead_size_percentage",
          "transaction_table_num_tablets_per_tserver",
          "ysql_enable_auto_analyze");

  /**
   * Gflags to ignore in a node's server.conf when neither YBA nor the user set them. The local
   * provider, used in tests, adds the memory ratio to every server.conf.
   */
  public static final Set<String> EXTRA_SERVER_CONF_GFLAGS =
      ImmutableSet.of(TRANSACTION_TABLE_NUM_TABLETS, DEFAULT_MEMORY_LIMIT_TO_RAM_RATIO);

  /** What /varz shows in place of the value of a gflag tagged sensitive_info, even an unset one. */
  public static final String MASKED_GFLAG_VALUE = "***";

  public static final Set<String> YSQL_HBA_GFLAGS =
      ImmutableSet.of(YSQL_HBA_CONF_CSV, YSQL_HBA_CONF);

  public static final String YSQL_HBA_REQUIRES_AUTH_ERROR =
      "Cannot set ysql_hba_conf_csv or ysql_hba_conf while YSQL auth is disabled";

  private static final CSVFormat CSV_FORMAT =
      CSVFormat.DEFAULT.builder().setRecordSeparator("").build();
  private static final Pattern LOG_LINE_PREFIX_PATTERN =
      Pattern.compile(
          "^\"?\\s*log_line_prefix\\s*=\\s*'?([^']+)'?\\s*\"?$", Pattern.CASE_INSENSITIVE);
  private static final String DEFAULT_LOG_LINE_PREFIX = "%m [%p] ";

  public static final Set<String> GFLAGS_FORBIDDEN_TO_OVERRIDE =
      ImmutableSet.<String>builder()
          .add(PLACEMENT_CLOUD)
          .add(PLACEMENT_REGION)
          .add(PLACEMENT_ZONE)
          .add(PLACEMENT_UUID)
          .add(FS_DATA_DIRS)
          .add(MASTER_ADDRESSES)
          .add(CLUSTER_UUID)
          .add(REPLICATION_FACTOR)
          .add(TXN_TABLE_WAIT_MIN_TS_COUNT)
          .add(USE_NODE_HOSTNAME_FOR_LOCAL_TSERVER)
          .add(SERVER_BROADCAST_ADDRESSES)
          .add(RPC_BIND_ADDRESSES)
          .add(TSERVER_MASTER_ADDRS)
          .add(USE_PRIVATE_IP)
          .add(WEBSERVER_PORT)
          .add(WEBSERVER_INTERFACE)
          .add(POSTMASTER_CGROUP)
          .add(ALLOW_INSECURE_CONNECTIONS)
          .add(CERT_NODE_FILENAME)
          .add(CERTS_DIR)
          .add(CERTS_FOR_CLIENT_DIR)
          .build();

  private static final Map<String, StringIntentAccessor> COMMON_GFLAG_TO_INTENT_ACCESSOR =
      ImmutableMap.<String, StringIntentAccessor>builder()
          .put(ENABLE_YSQL, boolAccessor(u -> u.enableYSQL, (u, v) -> u.enableYSQL = v))
          .put(
              YSQL_ENABLE_AUTH, boolAccessor(u -> u.enableYSQLAuth, (u, v) -> u.enableYSQLAuth = v))
          .put(
              USE_NODE_TO_NODE_ENCRYPTION,
              boolAccessor(u -> u.enableNodeToNodeEncrypt, (u, v) -> u.enableNodeToNodeEncrypt = v))
          .put(
              USE_CLIENT_TO_SERVER_ENCRYPTION,
              boolAccessor(
                  u -> u.enableClientToNodeEncrypt, (u, v) -> u.enableClientToNodeEncrypt = v))
          .build();
  private static final Map<String, StringIntentAccessor> TSERVER_GFLAG_TO_INTENT_ACCESSOR =
      ImmutableMap.<String, StringIntentAccessor>builder()
          .putAll(COMMON_GFLAG_TO_INTENT_ACCESSOR)
          .put(START_CQL_PROXY, boolAccessor(u -> u.enableYCQL, (u, v) -> u.enableYCQL = v))
          .put(
              USE_CASSANDRA_AUTHENTICATION,
              boolAccessor(u -> u.enableYCQLAuth, (u, v) -> u.enableYCQLAuth = v))
          .put(START_REDIS_PROXY, boolAccessor(u -> u.enableYEDIS, (u, v) -> u.enableYEDIS = v))
          .build();
  private static final Map<String, StringIntentAccessor> MASTER_GFLAG_TO_INTENT_ACCESSOR =
      ImmutableMap.<String, StringIntentAccessor>builder()
          .putAll(COMMON_GFLAG_TO_INTENT_ACCESSOR)
          .build();
  private static final Map<String, StringIntentAccessor> GFLAG_TO_INTENT_ACCESSOR =
      ImmutableMap.<String, StringIntentAccessor>builder()
          .putAll(TSERVER_GFLAG_TO_INTENT_ACCESSOR)
          .build();

  /**
   * Returns true if we should use secondary ip for node (in case of dual NIC)
   *
   * @param universe
   * @param node
   * @param cloudEnabled
   * @return
   */
  public static boolean isUseSecondaryIP(
      Universe universe, NodeDetails node, boolean cloudEnabled) {
    boolean legacyNet =
        universe.getConfig().getOrDefault(Universe.DUAL_NET_LEGACY, "true").equals("true");
    boolean isDualNet =
        cloudEnabled
            && node.cloudInfo.secondary_private_ip != null
            && !node.cloudInfo.secondary_private_ip.equals("null");
    return isDualNet && !legacyNet;
  }

  /**
   * Return the map of default gflags which will be passed as extra gflags to the db nodes.
   *
   * @param taskParam
   * @param universe
   * @param userIntent
   * @param useHostname
   * @param config
   * @return
   */
  public static Map<String, String> getAllDefaultGFlags(
      AnsibleConfigureServers.Params taskParam,
      Universe universe,
      UniverseDefinitionTaskParams.UserIntent userIntent,
      boolean useHostname,
      RuntimeConfGetter confGetter) {
    Map<String, String> extra_gflags = new TreeMap<>();
    extra_gflags.put(PLACEMENT_CLOUD, taskParam.getProvider().getCode());
    extra_gflags.put(PLACEMENT_REGION, taskParam.getRegion().getCode());
    extra_gflags.put(PLACEMENT_ZONE, taskParam.getAZ().getCode());
    extra_gflags.put(MAX_LOG_SIZE, "256");
    extra_gflags.put(UNDEFOK, ENABLE_YSQL);
    extra_gflags.put(METRIC_NODE_NAME, taskParam.nodeName);
    extra_gflags.put(PLACEMENT_UUID, String.valueOf(taskParam.placementUuid));

    String mountPoints = getMountPoints(taskParam);
    if (mountPoints != null && mountPoints.length() > 0) {
      extra_gflags.put(FS_DATA_DIRS, mountPoints);
    } else {
      throw new RuntimeException("mountpoints and numVolumes are missing from taskParam");
    }

    if (universe.getUniverseDetails().fipsEnabled) {
      extra_gflags.put(OPENSSL_REQUIRE_FIPS, "true");
    }

    boolean isMultiRegion =
        universe.getConfig().getOrDefault(Universe.IS_MULTIREGION, "false").equals("true");
    if (isMultiRegion) {
      extra_gflags.put(RAFT_HEARTBEAT_INTERVAL, String.valueOf(1500));
      extra_gflags.put(LEADER_LEASE_DURATION_MS, String.valueOf(6000));
      extra_gflags.put(LEADER_FAILURE_MAX_MISSED_HEARTBEAT_PERIODS, String.valueOf(5));
      extra_gflags.put(TRANSACTION_RPC_TIMEOUT_MS, String.valueOf(7500));
    }
    // TODO cloudEnabled is supposed to be a static config but this is read from runtime config to
    // make itests work.
    boolean cloudEnabled =
        confGetter.getConfForScope(
            Customer.get(universe.getCustomerId()), CustomerConfKeys.cloudEnabled);
    NodeDetails node = universe.getNode(taskParam.nodeName);
    boolean isDualNet =
        cloudEnabled
            && node.cloudInfo.secondary_private_ip != null
            && !node.cloudInfo.secondary_private_ip.equals("null");

    boolean useSecondaryIp = isUseSecondaryIP(universe, node, cloudEnabled);

    if (node.dedicatedTo != null) {
      extra_gflags.put(
          DEFAULT_MEMORY_LIMIT_TO_RAM_RATIO, DEFAULT_MAX_MEMORY_USAGE_RATIO_FOR_DEDICATED);
    }

    if (universe.getUniverseDetails().getPrimaryCluster().userIntent.isUseClockbound()) {
      extra_gflags.put(TIME_SOURCE, "clockbound");
    }

    if (universe.getUniverseDetails().getPrimaryCluster().userIntent.getMultiTenancy() != null) {
      MultiTenancyConfig mTConfig =
          universe.getUniverseDetails().getPrimaryCluster().userIntent.getMultiTenancy();
      extra_gflags.put(ENABLE_QOS, mTConfig.isEnableQos() ? "true" : "false");
      if (mTConfig.getQosMaxDbCount() != null) {
        extra_gflags.put(QOS_MAX_DB_COUNT, mTConfig.getQosMaxDbCount().toString());
      }
      if (mTConfig.getQosMaxDbCpuPercent() != null) {
        extra_gflags.put(QOS_MAX_DB_CPU_PERCENT, mTConfig.getQosMaxDbCpuPercent().toString());
      }
    }

    String processType = taskParam.getProperty("processType");
    if (processType == null) {
      extra_gflags.put(MASTER_ADDRESSES, "");
    } else if (processType.equals(UniverseTaskBase.ServerType.TSERVER.name())) {
      long historyRetentionBufferSecs =
          confGetter.getConfForScope(
              universe, UniverseConfKeys.pitEnabledBackupsRetentionBufferTimeSecs);
      extra_gflags.putAll(
          getTServerDefaultGflags(
              taskParam,
              universe,
              userIntent,
              useHostname,
              useSecondaryIp,
              isDualNet,
              historyRetentionBufferSecs));
    } else {
      Map<String, String> masterGFlags =
          getMasterDefaultGFlags(
              taskParam, universe, useHostname, useSecondaryIp, isDualNet, confGetter);
      // Merge into masterGFlags.
      mergeCSVs(masterGFlags, extra_gflags, UNDEFOK, false);
      extra_gflags.putAll(masterGFlags);
    }

    // Set on both master and tserver processes to allow db to validate inter-node RPCs.
    extra_gflags.put(CLUSTER_UUID, String.valueOf(taskParam.getUniverseUUID()));

    if (taskParam.getCurrentClusterType() == UniverseDefinitionTaskParams.ClusterType.PRIMARY
        && taskParam.setTxnTableWaitCountFlag) {
      extra_gflags.put(
          TXN_TABLE_WAIT_MIN_TS_COUNT,
          Integer.toString(universe.getUniverseDetails().getPrimaryCluster().userIntent.numNodes));
    }

    if (taskParam.callhomeLevel != null) {
      extra_gflags.put(CALLHOME_COLLECTION_LEVEL, taskParam.callhomeLevel.toString().toLowerCase());
      if (taskParam.callhomeLevel == CallHomeManager.CollectionLevel.NONE) {
        extra_gflags.put(CALLHOME_ENABLED, "false");
      }
    }

    Map<String, String> ysqlGFlags =
        getYSQLGFlags(taskParam, universe, useHostname, useSecondaryIp);
    // Merge, don't replace: the tserver defaults above can carry new install ysql_pg_conf_csv
    // entries (e.g. yb_enable_cbo=on).
    if (ysqlGFlags.containsKey(YSQL_PG_CONF_CSV)) {
      ysqlGFlags.put(
          YSQL_PG_CONF_CSV,
          overrideWithTelemetryYsqlPgConfCsv(
              extra_gflags.get(YSQL_PG_CONF_CSV), ysqlGFlags.get(YSQL_PG_CONF_CSV)));
    }
    extra_gflags.putAll(ysqlGFlags);
    extra_gflags.putAll(getYCQLGFlags(taskParam, universe, useHostname, useSecondaryIp));
    extra_gflags.putAll(getCertsAndTlsGFlags(taskParam, universe));

    if (universe.getUniverseDetails().xClusterInfo.isSourceRootCertDirPathGflagConfigured()) {
      extra_gflags.put(
          XClusterConfigTaskBase.XCLUSTER_ROOT_CERTS_DIR_GFLAG,
          universe.getUniverseDetails().xClusterInfo.sourceRootCertDirPath);
    }
    // This flag needs to be set during major version upgrade to being compatible with the old
    // postgres version.
    if (taskParam.enableYSQL
        && taskParam.ysqlMajorVersionUpgradeState != null
        && UpgradeDetails.ALLOWED_UPGRADE_STATE_TO_SET_COMPATIBILITY_FLAG.contains(
            taskParam.ysqlMajorVersionUpgradeState)) {
      extra_gflags.put(YB_MAJOR_VERSION_UPGRADE_COMPATIBILITY, "11");
    }

    return extra_gflags;
  }

  private static List<GFlagGroup> extractGroups(
      List<GroupName> requestedGroups, String ybdbVersion) {
    if (ybdbVersion == null || requestedGroups == null || requestedGroups.isEmpty()) {
      return null;
    }
    List<GFlagGroup> result = new ArrayList<>();
    if (Util.compareYBVersions(
            ybdbVersion, GFLAG_GROUPS_STABLE_VERSION, GFLAG_GROUPS_PREVIEW_VERSION, true)
        < 0) {
      LOG.warn(
          "GFlag groups not supported in current version: "
              + ybdbVersion
              + ". Only supported for DB versions >= "
              + GFLAG_GROUPS_STABLE_VERSION);
      throw new PlatformServiceException(
          BAD_REQUEST,
          "GFlag groups not supported in current version: "
              + ybdbVersion
              + ". Only supported for DB versions >= "
              + GFLAG_GROUPS_STABLE_VERSION);
    }
    try {
      GFlagsValidation gFlagsValidation =
          StaticInjectorHolder.injector().instanceOf(GFlagsValidation.class);
      List<GFlagGroup> gflagGroups = gFlagsValidation.extractGFlagGroups(ybdbVersion);
      for (GroupName requestedGroup : requestedGroups) {
        Optional<GFlagGroup> gFlagGroup =
            gflagGroups.stream().filter(gFlag -> gFlag.groupName == requestedGroup).findFirst();
        if (!gFlagGroup.isPresent()) {
          throw new PlatformServiceException(BAD_REQUEST, "Unknown gflag group: " + requestedGroup);
        }
        result.add(gFlagGroup.get());
      }
      return result;
    } catch (IOException e) {
      throw new PlatformServiceException(
          INTERNAL_SERVER_ERROR,
          String.format(
              "Failed to fetch GFlag groups for YBDB version %s: %s", ybdbVersion, e.getMessage()));
    }
  }

  /** Return the map of ybc flags which will be passed to the db nodes. */
  public static Map<String, String> getYbcFlags(
      Universe universe,
      AnsibleConfigureServers.Params taskParam,
      RuntimeConfGetter confGetter,
      Config config,
      Map<String, String> customYbcGflags) {
    NodeDetails node = universe.getNode(taskParam.nodeName);
    // Both for old clusters and new, binding to both IPs works.
    boolean isDualNet =
        confGetter.getConfForScope(
                Customer.get(universe.getCustomerId()), CustomerConfKeys.cloudEnabled)
            && node.cloudInfo.secondary_private_ip != null
            && !node.cloudInfo.secondary_private_ip.equals("null");
    String serverAddresses =
        isDualNet
            ? String.format("%s,%s", node.cloudInfo.private_ip, node.cloudInfo.secondary_private_ip)
            : node.cloudInfo.private_ip;

    UniverseDefinitionTaskParams universeDetails = universe.getUniverseDetails();
    Cluster cluster = universeDetails.getClusterByUuid(node.placementUuid);
    UserIntent userIntent = taskParam.userIntent;
    if (userIntent == null) {
      userIntent = cluster.userIntent;
    }
    Provider provider = Util.getProviderByAz(node.azUuid);
    String ybHomeDir = provider.getYbHome();
    Map<String, String> ybcFlags = new TreeMap<>();
    ybcFlags.put("v", "1");
    ybcFlags.put("server_address", serverAddresses);
    ybcFlags.put(
        "server_port",
        Integer.toString(
            taskParam.overrideNodePorts
                ? taskParam.communicationPorts.ybControllerrRpcPort
                : node.ybControllerRpcPort));
    ybcFlags.put("log_dir", provider.getYbHome() + YBC_LOG_SUBDIR);
    ybcFlags.put("cores_dir", provider.getYbHome() + CORES_DIR_PATH);

    ybcFlags.put("yb_master_address", node.cloudInfo.private_ip);
    ybcFlags.put(
        "yb_master_webserver_port",
        Integer.toString(
            taskParam.overrideNodePorts
                ? taskParam.communicationPorts.masterHttpPort
                : node.masterHttpPort));
    ybcFlags.put(
        "yb_tserver_webserver_port",
        Integer.toString(
            taskParam.overrideNodePorts
                ? taskParam.communicationPorts.tserverHttpPort
                : node.tserverHttpPort));

    // For "yb_tserver_address", private_ip works for cloud cases,
    // since pgsql_bind_address is set to 0.0.0.0 or private_ip.
    // Also, /varz endpoint works, since webserver_interface is set to private_ip.
    ybcFlags.put("yb_tserver_address", node.cloudInfo.private_ip);
    ybcFlags.put("redis_cli", ybHomeDir + REDIS_CLI_PATH);
    ybcFlags.put("yb_admin", ybHomeDir + YB_ADMIN_PATH);
    ybcFlags.put("yb_ctl", ybHomeDir + YB_CTL_PATH);
    ybcFlags.put("ysql_dump", ybHomeDir + YSQL_DUMP_PATH);
    ybcFlags.put("ysql_dumpall", ybHomeDir + YSQL_DUMPALL_PATH);
    ybcFlags.put("ysqlsh", ybHomeDir + YSQLSH_PATH);
    ybcFlags.put("ycqlsh", ybHomeDir + YCQLSH_PATH);
    ybcFlags.put("log_filename", YBC_LOG_FILENAME);
    ybcFlags.put("log_utc_time", "true");
    ybcFlags.put(
        YBC_DISK_IO_REQUEST_SIZE,
        Long.toString(
            confGetter.getConfForScope(universe, UniverseConfKeys.ybcPerDiskIoRequestSize)));
    // Write default values for disk read/write bytes per sec so that resetToDefaults for throttle
    // params falls back to these values.
    ybcFlags.put(
        YBC_DISK_READ_BYTES_PER_SECOND,
        Long.toString(
            confGetter.getConfForScope(
                universe, UniverseConfKeys.defaultDiskIoReadBytesPerSecond)));
    ybcFlags.put(
        YBC_DISK_WRITE_BYTES_PER_SECOND,
        Long.toString(
            confGetter.getConfForScope(
                universe, UniverseConfKeys.defaultDiskIoWriteBytesPerSecond)));

    if (taskParam.enableNodeToNodeEncrypt) {
      ybcFlags.put(CERT_NODE_FILENAME, node.cloudInfo.private_ip);
    }
    if (MapUtils.isNotEmpty(userIntent.ybcFlags)) {
      ybcFlags.putAll(userIntent.ybcFlags);
    }
    // Append the custom_tmp gflag to the YBC gflag.
    String ybcTempDir = GFlagsUtil.getCustomTmpDirectory(confGetter, node, universe);
    // PLAT-10007 use ybc-data instead of /tmp
    if (ybcTempDir.equals("/tmp")) {
      ybcTempDir = getDataDirectoryPath(provider, userIntent, node, config) + "/ybc-data";
    }
    ybcFlags.put(TMP_DIRECTORY, ybcTempDir);
    if (EncryptionInTransitUtil.isRootCARequired(taskParam)) {
      String certsNodeDir = CertificateHelper.getCertsNodeDir(ybHomeDir);
      ybcFlags.put("certs_dir_name", certsNodeDir);
    }
    String nfsDirs = confGetter.getConfForScope(universe, UniverseConfKeys.nfsDirs);
    ybcFlags.put("nfs_dirs", nfsDirs);
    ybcFlags.putAll(customYbcGflags);
    if (Util.isLocal(cluster)) {
      // In case of local provider, we want ybc to use /tmp directory
      // inside the respective node folder.
      ybcFlags.put(TMP_DIRECTORY, ybHomeDir + "/tmp");
    }
    return ybcFlags;
  }

  /** Return the map of ybc flags which will be passed to the db nodes. */
  public static Map<String, String> getYbcFlagsForK8s(
      Universe universe,
      String nodeName,
      boolean listenOnAllInterfaces,
      int hardwareConcurrency,
      Map<String, String> customYbcGflags,
      RuntimeConfGetter confGetter) {
    NodeDetails node = universe.getNode(nodeName);
    UniverseDefinitionTaskParams universeDetails = universe.getUniverseDetails();
    Cluster cluster = universeDetails.getClusterByUuid(node.placementUuid);
    UserIntent userIntent = cluster.userIntent;

    Provider provider = Util.getProviderForNode(node, cluster);
    String ybHomeDir = provider.getYbHome();
    String serverAddress =
        listenOnAllInterfaces
            ? (userIntent.enableIPV6 ? "[::]" : "0.0.0.0")
            : node.cloudInfo.private_ip;
    Map<String, String> ybcFlags = new TreeMap<>();
    ybcFlags.put("v", "1");
    ybcFlags.put("server_address", serverAddress);
    ybcFlags.put("server_port", Integer.toString(node.ybControllerRpcPort));
    ybcFlags.put("log_dir", K8S_YBC_LOG_SUBDIR);
    ybcFlags.put("cores_dir", K8S_YBC_CORES_DIR);
    ybcFlags.put("yb_master_webserver_port", Integer.toString(node.masterHttpPort));
    ybcFlags.put("yb_tserver_webserver_port", Integer.toString(node.tserverHttpPort));
    ybcFlags.put("yb_tserver_address", node.cloudInfo.private_ip);
    ybcFlags.put("redis_cli", ybHomeDir + REDIS_CLI_PATH);
    ybcFlags.put("yb_admin", ybHomeDir + YB_ADMIN_PATH);
    ybcFlags.put("yb_ctl", ybHomeDir + YB_CTL_PATH);
    ybcFlags.put("ysql_dump", ybHomeDir + YSQL_DUMP_PATH);
    ybcFlags.put("ysql_dumpall", ybHomeDir + YSQL_DUMPALL_PATH);
    ybcFlags.put("ysqlsh", ybHomeDir + YSQLSH_PATH);
    ybcFlags.put("ycqlsh", ybHomeDir + YCQLSH_PATH);
    ybcFlags.put("log_filename", YBC_LOG_FILENAME);
    ybcFlags.put("log_utc_time", "true");

    ybcFlags.putAll(
        getCommonYbcGflags(confGetter, universe, Integer.toString(hardwareConcurrency)));
    if (MapUtils.isNotEmpty(userIntent.ybcFlags)) {
      ybcFlags.putAll(userIntent.ybcFlags);
    }
    if (EncryptionInTransitUtil.isRootCARequired(universeDetails)) {
      ybcFlags.put("certs_dir_name", "/opt/certs/yugabyte");
      ybcFlags.put("cert_node_filename", node.cloudInfo.private_ip);
    }
    ybcFlags.putAll(customYbcGflags);
    return ybcFlags;
  }

  /**
   * YBC gflags used in both immutable/non-immutable case
   *
   * @param confGetter
   * @param universe
   * @param hardwareConcurrencyStr
   * @return Map of YBC gflags
   */
  public static Map<String, String> getCommonYbcGflags(
      RuntimeConfGetter confGetter, Universe universe, String hardwareConcurrencyStr) {
    Map<String, String> ybcFlags = new TreeMap<>();
    ybcFlags.put("hardware_concurrency", hardwareConcurrencyStr);
    ybcFlags.put(
        YBC_DISK_IO_REQUEST_SIZE,
        Long.toString(
            confGetter.getConfForScope(universe, UniverseConfKeys.ybcPerDiskIoRequestSize)));
    // Write default values for disk read/write bytes per sec so that resetToDefaults for throttle
    // params falls back to these values.
    ybcFlags.put(
        YBC_DISK_READ_BYTES_PER_SECOND,
        Long.toString(
            confGetter.getConfForScope(
                universe, UniverseConfKeys.defaultDiskIoReadBytesPerSecond)));
    ybcFlags.put(
        YBC_DISK_WRITE_BYTES_PER_SECOND,
        Long.toString(
            confGetter.getConfForScope(
                universe, UniverseConfKeys.defaultDiskIoWriteBytesPerSecond)));
    return ybcFlags;
  }

  public static String getYbHomeDir(String providerUUID) {
    if (providerUUID == null) {
      return CommonUtils.DEFAULT_YB_HOME_DIR;
    }
    return Provider.getOrBadRequest(UUID.fromString(providerUUID)).getYbHome();
  }

  /** Directory on the node that holds files referenced by gflags, such as JWKS keys. */
  public static String getRemoteGFlagFilesPath(Provider provider) {
    if (provider.getCloudCode() == CloudType.kubernetes) {
      return K8S_GFLAG_REMOTE_FILES_PATH;
    }
    return provider.getYbHome() + GFLAG_REMOTE_FILES_PATH;
  }

  private static String getRemoteGFlagFilesPath(@Nullable String providerUUID) {
    if (providerUUID == null) {
      return getYbHomeDir(null) + GFLAG_REMOTE_FILES_PATH;
    }
    return getRemoteGFlagFilesPath(Provider.getOrBadRequest(UUID.fromString(providerUUID)));
  }

  private static String getMasterAddrs(
      AnsibleConfigureServers.Params taskParam, Universe universe, boolean useSecondaryIp) {
    String masterAddresses = taskParam.getMasterAddrsOverride();
    if (StringUtils.isBlank(masterAddresses)) {
      masterAddresses = universe.getMasterAddresses(false, useSecondaryIp);
    }
    return masterAddresses;
  }

  private static Map<String, String> getTServerDefaultGflags(
      AnsibleConfigureServers.Params taskParam,
      Universe universe,
      UniverseDefinitionTaskParams.UserIntent userIntent,
      boolean useHostname,
      boolean useSecondaryIp,
      boolean isDualNet,
      long historyRetentionBufferSecs) {
    Map<String, String> gflags = new TreeMap<>();
    NodeDetails node = universe.getNode(taskParam.nodeName);
    String masterAddresses = getMasterAddrs(taskParam, universe, useSecondaryIp);
    String privateIp = node.cloudInfo.private_ip;
    int tserverRpcPort =
        taskParam.overrideNodePorts
            ? taskParam.communicationPorts.tserverRpcPort
            : node.tserverRpcPort;
    int tserverHttpPort =
        taskParam.overrideNodePorts
            ? taskParam.communicationPorts.tserverHttpPort
            : node.tserverHttpPort;
    int redisServerHttpPort =
        taskParam.overrideNodePorts
            ? taskParam.communicationPorts.redisServerHttpPort
            : node.redisServerHttpPort;
    int redisServerRpcPort =
        taskParam.overrideNodePorts
            ? taskParam.communicationPorts.redisServerRpcPort
            : node.redisServerRpcPort;

    gflags.putAll(universe.getNewInstallGFlags(ServerType.TSERVER));

    if (useHostname) {
      gflags.put(SERVER_BROADCAST_ADDRESSES, String.format("%s:%s", privateIp, tserverRpcPort));
      gflags.put(USE_NODE_HOSTNAME_FOR_LOCAL_TSERVER, "true");
    } else {
      gflags.put(SERVER_BROADCAST_ADDRESSES, "");
    }
    gflags.put(RPC_BIND_ADDRESSES, String.format("%s:%s", privateIp, tserverRpcPort));
    gflags.put(TSERVER_MASTER_ADDRS, masterAddresses);

    if (useSecondaryIp) {
      String bindAddressPrimary = String.format("%s:%s", node.cloudInfo.private_ip, tserverRpcPort);
      String bindAddressSecondary =
          String.format("%s:%s", node.cloudInfo.secondary_private_ip, tserverRpcPort);
      String bindAddresses = bindAddressSecondary + "," + bindAddressPrimary;
      gflags.put(RPC_BIND_ADDRESSES, bindAddresses);
    } else if (isDualNet) {
      // We want the broadcast address to be secondary so that
      // it gets populated correctly for the client discovery tables.
      gflags.put(SERVER_BROADCAST_ADDRESSES, node.cloudInfo.secondary_private_ip);
      gflags.put(USE_PRIVATE_IP, "cloud");
    }

    gflags.put(WEBSERVER_PORT, Integer.toString(tserverHttpPort));
    gflags.put(WEBSERVER_INTERFACE, privateIp);
    gflags.put(
        REDIS_PROXY_BIND_ADDRESS,
        String.format("%s:%s", privateIp, Integer.toString(redisServerRpcPort)));
    if (userIntent.enableYEDIS) {
      gflags.put(REDIS_PROXY_WEBSERVER_PORT, Integer.toString(redisServerHttpPort));
    } else {
      gflags.put(START_REDIS_PROXY, "false");
    }
    if (taskParam.cgroupSize > 0
        && !universe.getUniverseDetails().getPrimaryCluster().userIntent.isQosEnabled()) {
      gflags.put(POSTMASTER_CGROUP, YSQL_CGROUP_PATH);
    }
    // Add timestamp_history_retention_sec gflag if required.
    Duration timestampHistoryRetentionForPITR =
        Schedule.getMaxBackupIntervalInUniverseForPITRestore(
            universe.getUniverseUUID(),
            true /* includeIntermediate */,
            null /* excludeScheduleUUID */);
    if (timestampHistoryRetentionForPITR.toSeconds() > 0L) {
      gflags.put(
          TIMESTAMP_HISTORY_RETENTION_INTERVAL_SEC,
          Long.toString(timestampHistoryRetentionForPITR.toSeconds() + historyRetentionBufferSecs));
    }
    return gflags;
  }

  public static String getCustomTmpDirectory(
      RuntimeConfGetter confGetter, @NotNull NodeDetails node, Universe universe) {
    return getCustomTmpDirectory(
        confGetter,
        universe,
        universe.getCluster(node.placementUuid),
        node.azUuid,
        node.isMaster,
        node.isTserver);
  }

  public static String getCustomTmpDirectory(
      RuntimeConfGetter confGetter,
      Universe universe,
      Cluster cluster,
      @Nullable UUID azUuid,
      boolean isMaster,
      boolean isTserver) {
    Map<String, String> res = new HashMap<>();
    if (isMaster) {
      res.putAll(
          getGFlagsForAZ(
              azUuid,
              UniverseTaskBase.ServerType.MASTER,
              cluster,
              universe.getUniverseDetails().clusters));
    }
    if (isTserver) {
      res.putAll(
          getGFlagsForAZ(
              azUuid,
              UniverseTaskBase.ServerType.TSERVER,
              cluster,
              universe.getUniverseDetails().clusters));
    }
    String result = res.get(TMP_DIRECTORY);
    if (result == null) {
      Provider provider;
      if (azUuid == null) {
        UUID providerUUID = Util.getSingleProviderUUID(cluster);
        provider = Provider.getOrBadRequest(providerUUID);
      } else {
        provider = AvailabilityZone.getOrBadRequest(azUuid).getProvider();
      }
      result = confGetter.getConfForScope(provider, ProviderConfKeys.remoteTmpDirectory);
    }
    return result == null ? DEFAULT_TMP_DIRECTORY : result;
  }

  /** Normalizes a tmp directory path for comparison. */
  public static String normalizeTmpDirectoryPath(String path) {
    if (path == null || path.trim().isEmpty()) {
      return DEFAULT_TMP_DIRECTORY;
    }
    return Paths.get(path.trim()).normalize().toString();
  }

  /** Returns the effective DB tmp_dir from gflags, or {@link #DEFAULT_TMP_DIRECTORY} if unset. */
  public static String getEffectiveDbTmpDir(Map<String, String> gflags) {
    if (gflags == null) {
      return DEFAULT_TMP_DIRECTORY;
    }
    return normalizeTmpDirectoryPath(gflags.get(TMP_DIRECTORY));
  }

  /**
   * Validates that on-prem provider {@code remoteTmpDirectory} matches master/tserver {@code
   * tmp_dir} gflags. Returns an error message if inconsistent, or {@code null} if valid or not
   * applicable.
   */
  public static String checkTmpDirGflagConsistency(
      RuntimeConfGetter confGetter,
      Provider provider,
      Cluster cluster,
      Collection<Cluster> allClusters) {
    if (provider.getCloudCode() != CloudType.onprem) {
      return null;
    }
    String providerTmp =
        normalizeTmpDirectoryPath(
            confGetter.getConfForScope(provider, ProviderConfKeys.remoteTmpDirectory));
    String clusterName =
        cluster.userIntent.universeName != null
            ? cluster.userIntent.universeName
            : cluster.uuid.toString();

    for (UUID azUuid : getAzUuidsForTmpDirGflagCheck(cluster, provider)) {
      for (ServerType serverType : ImmutableList.of(ServerType.MASTER, ServerType.TSERVER)) {
        Map<String, String> gflags = getGFlagsForAZ(azUuid, serverType, cluster, allClusters);
        String dbTmp = getEffectiveDbTmpDir(gflags);
        if (!Paths.get(providerTmp).equals(Paths.get(dbTmp))) {
          return String.format(
              "Provider remote tmp directory is '%s', but tmp_dir gflag is '%s' for %s on cluster"
                  + " '%s'. Set tmp_dir='%s' in master and tserver gflags to match the provider"
                  + " configuration, or disable this check by setting '%s' to true on the provider"
                  + " runtime configuration.",
              providerTmp,
              dbTmp,
              serverType.name().toLowerCase(),
              clusterName,
              providerTmp,
              ProviderConfKeys.skipTmpDirGflagConsistencyCheck.getKey());
        }
      }
    }
    return null;
  }

  private static Collection<UUID> getAzUuidsForTmpDirGflagCheck(
      Cluster cluster, Provider provider) {
    PlacementInfo placementInfo = cluster.getOverallPlacement();
    if (placementInfo == null || placementInfo.getAllAZUUIDs().isEmpty()) {
      return Collections.singletonList(null);
    }
    return placementInfo
        .azInfoStream()
        .filter(az -> Objects.equals(provider.getUuid(), az.cloud.uuid))
        .map(az -> az.placementAZ.uuid)
        .collect(Collectors.toSet());
  }

  // A GCP passthrough load balancer keeps its own IP as the packet destination, health probes
  // included, so a proxy bound to the private IP alone refuses them. Any GCP load balancer: YBA
  // can't tell the user's kind, and a proxy load balancer works either way.
  public static boolean listensOnLoadBalancerAddress(@Nullable Cluster cluster) {
    return cluster != null
        && cluster.userIntent.providerType == CloudType.gcp
        && (cluster.userIntent.enableLB || ManagedLoadBalancerUtil.isEnabled(cluster));
  }

  private static Map<String, String> getYSQLGFlags(
      AnsibleConfigureServers.Params taskParam,
      Universe universe,
      Boolean useHostname,
      Boolean useSecondaryIp) {
    Map<String, String> gflags = new TreeMap<>();
    NodeDetails node = universe.getNode(taskParam.nodeName);
    String pgsqlProxyBindAddress = node.cloudInfo.private_ip;
    if (useHostname
        || useSecondaryIp
        || listensOnLoadBalancerAddress(universe.getCluster(node.placementUuid))) {
      pgsqlProxyBindAddress = "0.0.0.0";
    }

    if (taskParam.enableYSQL) {
      gflags.put(ENABLE_YSQL, "true");
      if (taskParam.enableConnectionPooling) {
        gflags.put(ENABLE_YSQL_CONN_MGR, "true");
        String ybdbVersion =
            universe.getUniverseDetails().getPrimaryCluster().userIntent.ybSoftwareVersion;
        if (Util.compareYBVersions(
                ybdbVersion,
                Util.CONNECTION_POOLING_DB_PREVIEW_FLAG_STABLE_VERSION,
                Util.CONNECTION_POOLING_DB_PREVIEW_FLAG_PREVIEW_VERSION,
                true)
            < 0) {
          gflags.put(ALLOWED_PREVIEW_FLAGS_CSV, ENABLE_YSQL_CONN_MGR);
        }
        gflags.put(
            PSQL_PROXY_BIND_ADDRESS,
            String.format(
                "%s:%s",
                pgsqlProxyBindAddress,
                taskParam.overrideNodePorts
                    ? taskParam.communicationPorts.internalYsqlServerRpcPort
                    : node.internalYsqlServerRpcPort));
        gflags.put(
            YSQL_CONN_MGR_PORT,
            String.valueOf(
                taskParam.overrideNodePorts
                    ? taskParam.communicationPorts.ysqlServerRpcPort
                    : node.ysqlServerRpcPort));
      } else {
        gflags.put(
            PSQL_PROXY_BIND_ADDRESS,
            String.format(
                "%s:%s",
                pgsqlProxyBindAddress,
                taskParam.overrideNodePorts
                    ? taskParam.communicationPorts.ysqlServerRpcPort
                    : node.ysqlServerRpcPort));
      }
      gflags.put(
          PSQL_PROXY_WEBSERVER_PORT,
          Integer.toString(
              taskParam.overrideNodePorts
                  ? taskParam.communicationPorts.ysqlServerHttpPort
                  : node.ysqlServerHttpPort));
      if (taskParam.enableYSQLAuth) {
        gflags.put(YSQL_ENABLE_AUTH, "true");
        gflags.put(YSQL_HBA_CONF_CSV, "local all yugabyte trust");
      } else {
        gflags.put(YSQL_ENABLE_AUTH, "false");
      }
      String ysqlPgConfCsv = getYsqlPgConfCsv(taskParam);
      if (StringUtils.isNotEmpty(ysqlPgConfCsv)) {
        gflags.put(YSQL_PG_CONF_CSV, ysqlPgConfCsv);
      }
    } else {
      gflags.put(ENABLE_YSQL, "false");
    }
    return gflags;
  }

  public static String getYsqlPgConfCsv(AnsibleConfigureServers.Params taskParams) {
    return getYsqlPgConfCsv(taskParams.getAuditLogConfig(), taskParams.getQueryLogConfig());
  }

  public static String getYsqlPgConfCsv(
      AuditLogConfig auditLogConfig, QueryLogConfig queryLogConfig) {
    return GFlagsUtil.mergeCSVs(
        getYsqlPgConfCsv(auditLogConfig), getYsqlPgConfCsv(queryLogConfig), true);
  }

  public static String getYsqlPgConfCsv(AuditLogConfig auditLogConfig) {
    List<String> ysqlPgConfCsvEntries = new ArrayList<>();
    if (auditLogConfig != null) {
      if (auditLogConfig.getYsqlAuditConfig() != null
          && auditLogConfig.getYsqlAuditConfig().isEnabled()) {
        YSQLAuditConfig ysqlAuditConfig = auditLogConfig.getYsqlAuditConfig();
        if (CollectionUtils.isNotEmpty(ysqlAuditConfig.getClasses())) {
          ysqlPgConfCsvEntries.add(
              "\"pgaudit.log='"
                  + ysqlAuditConfig.getClasses().stream()
                      .map(YSQLAuditConfig.YSQLAuditStatementClass::name)
                      .collect(Collectors.joining(","))
                  + "'\"");
        }
        ysqlPgConfCsvEntries.add(
            encodeBooleanPgAuditFlag("pgaudit.log_catalog", ysqlAuditConfig.isLogCatalog()));
        ysqlPgConfCsvEntries.add(
            encodeBooleanPgAuditFlag("pgaudit.log_client", ysqlAuditConfig.isLogClient()));
        if (ysqlAuditConfig.getLogLevel() != null) {
          ysqlPgConfCsvEntries.add("pgaudit.log_level=" + ysqlAuditConfig.getLogLevel().name());
        }
        ysqlPgConfCsvEntries.add(
            encodeBooleanPgAuditFlag("pgaudit.log_parameter", ysqlAuditConfig.isLogParameter()));
        if (ysqlAuditConfig.getLogParameterMaxSize() != null) {
          ysqlPgConfCsvEntries.add(
              "pgaudit.log_parameter_max_size=" + ysqlAuditConfig.getLogParameterMaxSize());
        }
        ysqlPgConfCsvEntries.add(
            encodeBooleanPgAuditFlag("pgaudit.log_relation", ysqlAuditConfig.isLogRelation()));
        ysqlPgConfCsvEntries.add(
            encodeBooleanPgAuditFlag("pgaudit.log_rows", ysqlAuditConfig.isLogRows()));
        ysqlPgConfCsvEntries.add(
            encodeBooleanPgAuditFlag("pgaudit.log_statement", ysqlAuditConfig.isLogStatement()));
        ysqlPgConfCsvEntries.add(
            encodeBooleanPgAuditFlag(
                "pgaudit.log_statement_once", ysqlAuditConfig.isLogStatementOnce()));
      }
    }
    return String.join(",", ysqlPgConfCsvEntries);
  }

  public static String getYsqlPgConfCsv(QueryLogConfig queryLogConfig) {
    List<String> ysqlPgConfCsvEntries = new ArrayList<>();
    if (queryLogConfig != null) {
      if (queryLogConfig.getYsqlQueryLogConfig() != null
          && queryLogConfig.getYsqlQueryLogConfig().isEnabled()) {
        YSQLQueryLogConfig ysqlQueryLogConfig = queryLogConfig.getYsqlQueryLogConfig();
        // Add log_line_prefix if specified in the API
        if (StringUtils.isNotEmpty(ysqlQueryLogConfig.getLogLinePrefix())) {
          ysqlPgConfCsvEntries.add(
              "\"log_line_prefix='" + ysqlQueryLogConfig.getLogLinePrefix() + "'\"");
        }
        ysqlPgConfCsvEntries.add(
            encodeBooleanPgAuditFlag("log_duration", ysqlQueryLogConfig.isLogDuration()));
        ysqlPgConfCsvEntries.add(
            encodeBooleanPgAuditFlag("debug_print_plan", ysqlQueryLogConfig.isDebugPrintPlan()));
        ysqlPgConfCsvEntries.add(
            encodeBooleanPgAuditFlag("log_connections", ysqlQueryLogConfig.isLogConnections()));
        ysqlPgConfCsvEntries.add(
            encodeBooleanPgAuditFlag(
                "log_disconnections", ysqlQueryLogConfig.isLogDisconnections()));
        ysqlPgConfCsvEntries.add(
            "log_min_error_statement=" + ysqlQueryLogConfig.getLogMinErrorStatement().name());
        ysqlPgConfCsvEntries.add(
            "log_error_verbosity=" + ysqlQueryLogConfig.getLogErrorVerbosity().name());
        ysqlPgConfCsvEntries.add("log_statement=" + ysqlQueryLogConfig.getLogStatement().name());
        if (ysqlQueryLogConfig.getLogMinDurationStatement() != null) {
          ysqlPgConfCsvEntries.add(
              "log_min_duration_statement=" + ysqlQueryLogConfig.getLogMinDurationStatement());
        }
      }
    }

    return String.join(",", ysqlPgConfCsvEntries);
  }

  private static String encodeBooleanPgAuditFlag(String flag, boolean value) {
    return flag + "=" + (value ? "ON" : "OFF");
  }

  private static Map<String, String> getYCQLGFlags(
      AnsibleConfigureServers.Params taskParam,
      Universe universe,
      Boolean useHostname,
      Boolean useSecondaryIp) {
    String processType = taskParam.getProperty("processType");
    Map<String, String> gflags = new TreeMap<>();
    NodeDetails node = universe.getNode(taskParam.nodeName);
    String cqlProxyBindAddress = node.cloudInfo.private_ip;
    if (useHostname
        || useSecondaryIp
        || listensOnLoadBalancerAddress(universe.getCluster(node.placementUuid))) {
      cqlProxyBindAddress = "0.0.0.0";
    }

    if (taskParam.enableYCQL) {
      if (processType == null || UniverseTaskBase.ServerType.TSERVER.name().equals(processType)) {
        gflags.put(START_CQL_PROXY, "true");
      }
      gflags.put(
          CSQL_PROXY_BIND_ADDRESS,
          String.format(
              "%s:%s",
              cqlProxyBindAddress,
              taskParam.overrideNodePorts
                  ? taskParam.communicationPorts.yqlServerRpcPort
                  : node.yqlServerRpcPort));
      gflags.put(
          CSQL_PROXY_WEBSERVER_PORT,
          Integer.toString(
              taskParam.overrideNodePorts
                  ? taskParam.communicationPorts.yqlServerHttpPort
                  : node.yqlServerHttpPort));
      if (taskParam.enableYCQLAuth) {
        gflags.put(USE_CASSANDRA_AUTHENTICATION, "true");
      } else {
        gflags.put(USE_CASSANDRA_AUTHENTICATION, "false");
      }
      gflags.putAll(getYcqlAuditFlags(taskParam));
    } else if (processType == null
        || UniverseTaskBase.ServerType.TSERVER.name().equals(processType)) {
      gflags.put(START_CQL_PROXY, "false");
    }
    return gflags;
  }

  private static Map<String, String> getYcqlAuditFlags(AnsibleConfigureServers.Params taskParams) {
    Map<String, String> result = new HashMap<>();
    AuditLogConfig auditLogConfig = taskParams.getAuditLogConfig();
    if (auditLogConfig != null) {
      if (auditLogConfig.getYcqlAuditConfig() != null
          && auditLogConfig.getYcqlAuditConfig().isEnabled()) {
        YCQLAuditConfig ycqlAuditConfig = auditLogConfig.getYcqlAuditConfig();
        result.put("ycql_enable_audit_log", "true");
        if (CollectionUtils.isNotEmpty(ycqlAuditConfig.getIncludedCategories())) {
          result.put(
              "ycql_audit_included_categories",
              ycqlAuditConfig.getIncludedCategories().stream()
                  .map(YCQLAuditConfig.YCQLAuditCategory::name)
                  .collect(Collectors.joining(",")));
        }
        if (CollectionUtils.isNotEmpty(ycqlAuditConfig.getExcludedCategories())) {
          result.put(
              "ycql_audit_excluded_categories",
              ycqlAuditConfig.getExcludedCategories().stream()
                  .map(YCQLAuditConfig.YCQLAuditCategory::name)
                  .collect(Collectors.joining(",")));
        }
        if (CollectionUtils.isNotEmpty(ycqlAuditConfig.getIncludedUsers())) {
          result.put(
              "ycql_audit_included_users", String.join(",", ycqlAuditConfig.getIncludedUsers()));
        }
        if (CollectionUtils.isNotEmpty(ycqlAuditConfig.getExcludedUsers())) {
          result.put(
              "ycql_audit_excluded_users", String.join(",", ycqlAuditConfig.getExcludedUsers()));
        }
        if (CollectionUtils.isNotEmpty(ycqlAuditConfig.getIncludedKeyspaces())) {
          result.put(
              "ycql_audit_included_keyspaces",
              String.join(",", ycqlAuditConfig.getIncludedKeyspaces()));
        }
        if (CollectionUtils.isNotEmpty(ycqlAuditConfig.getExcludedCategories())) {
          result.put(
              "ycql_audit_excluded_keyspaces",
              String.join(",", ycqlAuditConfig.getExcludedKeyspaces()));
        }
        if (ycqlAuditConfig.getLogLevel() != null) {
          result.put("ycql_audit_log_level", ycqlAuditConfig.getLogLevel().name());
        }
      }
    }
    return result;
  }

  public static Map<String, String> getCertsAndTlsGFlags(
      AnsibleConfigureServers.Params taskParam, Universe universe) {
    Map<String, String> gflags = new TreeMap<>();
    NodeDetails node = universe.getNode(taskParam.nodeName);
    String nodeToNodeString = String.valueOf(taskParam.enableNodeToNodeEncrypt);
    String clientToNodeString = String.valueOf(taskParam.enableClientToNodeEncrypt);
    String allowInsecureString = String.valueOf(taskParam.allowInsecure);
    String ybHomeDir = taskParam.getProvider().getYbHome();
    String certsDir = CertificateHelper.getCertsNodeDir(ybHomeDir);
    String certsForClientDir = CertificateHelper.getCertsForClientDir(ybHomeDir);

    gflags.put(USE_NODE_TO_NODE_ENCRYPTION, nodeToNodeString);
    gflags.put(USE_CLIENT_TO_SERVER_ENCRYPTION, clientToNodeString);
    gflags.put(ALLOW_INSECURE_CONNECTIONS, allowInsecureString);
    if (taskParam.enableClientToNodeEncrypt || taskParam.enableNodeToNodeEncrypt) {
      gflags.put(CERT_NODE_FILENAME, node.cloudInfo.private_ip);
    }
    if (EncryptionInTransitUtil.isRootCARequired(taskParam)) {
      gflags.put(CERTS_DIR, certsDir);
    }
    if (EncryptionInTransitUtil.isClientRootCARequired(taskParam)) {
      gflags.put(CERTS_FOR_CLIENT_DIR, certsForClientDir);
    }

    boolean httpsEnabledUI =
        universe.getConfig().getOrDefault(Universe.HTTPS_ENABLED_UI, "false").equals("true");
    if (httpsEnabledUI) {
      gflags.put(
          WEBSERVER_CERTIFICATE_FILE,
          String.format("%s/node.%s.crt", certsDir, node.cloudInfo.private_ip));
      gflags.put(
          WEBSERVER_PRIVATE_KEY_FILE,
          String.format("%s/node.%s.key", certsDir, node.cloudInfo.private_ip));
      gflags.put(WEBSERVER_CA_CERTIFICATE_FILE, String.format("%s/ca.crt", certsDir));
      gflags.put(WEBSERVER_REDIRECT_HTTP_TO_HTTPS, "true");
    }
    return gflags;
  }

  private static Map<String, String> getMasterDefaultGFlags(
      AnsibleConfigureServers.Params taskParam,
      Universe universe,
      Boolean useHostname,
      Boolean useSecondaryIp,
      Boolean isDualNet,
      RuntimeConfGetter confGetter) {
    Map<String, String> gflags = new TreeMap<>();
    NodeDetails node = universe.getNode(taskParam.nodeName);
    UniverseDefinitionTaskParams.UserIntent userIntent =
        universe.getUniverseDetails().getPrimaryCluster().userIntent;
    String masterAddresses = getMasterAddrs(taskParam, universe, useSecondaryIp);
    String privateIp = node.cloudInfo.private_ip;
    int masterRpcPort =
        taskParam.overrideNodePorts
            ? taskParam.communicationPorts.masterRpcPort
            : node.masterRpcPort;
    int masterHttpPort =
        taskParam.overrideNodePorts
            ? taskParam.communicationPorts.masterHttpPort
            : node.masterHttpPort;

    gflags.putAll(universe.getNewInstallGFlags(ServerType.MASTER));

    if (useHostname) {
      gflags.put(
          SERVER_BROADCAST_ADDRESSES,
          String.format("%s:%s", privateIp, Integer.toString(masterRpcPort)));
      gflags.put(USE_NODE_HOSTNAME_FOR_LOCAL_TSERVER, "true");
    } else {
      gflags.put(SERVER_BROADCAST_ADDRESSES, "");
    }

    if (!taskParam.isMasterInShellMode) {
      gflags.put(MASTER_ADDRESSES, masterAddresses);
    } else {
      gflags.put(MASTER_ADDRESSES, "");
    }

    gflags.put(RPC_BIND_ADDRESSES, String.format("%s:%s", privateIp, masterRpcPort));

    if (useSecondaryIp) {
      String bindAddressPrimary = String.format("%s:%s", node.cloudInfo.private_ip, masterRpcPort);
      String bindAddressSecondary =
          String.format("%s:%s", node.cloudInfo.secondary_private_ip, masterRpcPort);
      String bindAddresses = bindAddressSecondary + "," + bindAddressPrimary;
      gflags.put(RPC_BIND_ADDRESSES, bindAddresses);
    } else if (isDualNet) {
      gflags.put(USE_PRIVATE_IP, "cloud");
    }

    gflags.put(WEBSERVER_PORT, Integer.toString(masterHttpPort));
    gflags.put(WEBSERVER_INTERFACE, privateIp);

    boolean notifyPeerOnRemoval =
        confGetter.getConfForScope(universe, UniverseConfKeys.notifyPeerOnRemoval);
    if (!notifyPeerOnRemoval) {
      // By default, it is true in the DB.
      gflags.put(NOTIFY_PEER_OF_REMOVAL_FROM_CLUSTER, String.valueOf(notifyPeerOnRemoval));
      gflags.put(UNDEFOK, NOTIFY_PEER_OF_REMOVAL_FROM_CLUSTER);
    }
    if (taskParam.isMasterInShellMode || taskParam.masterJoinExistingCluster) {
      // Always set this to true in shell mode to avoid forming a cluster even if the master
      // addresses are set by mistake. Once the master joins an existing cluster, this is ignored.
      gflags.put(MASTER_JOIN_EXISTING_UNIVERSE, "true");
      gflags.merge(UNDEFOK, MASTER_JOIN_EXISTING_UNIVERSE, (v1, v2) -> mergeCSVs(v1, v2, false));
    }
    gflags.put(REPLICATION_FACTOR, String.valueOf(userIntent.replicationFactor));
    gflags.put(
        LOAD_BALANCER_INITIAL_DELAY_SECS, String.valueOf(DEFAULT_LOAD_BALANCER_INITIAL_DELAY_SECS));

    return gflags;
  }

  public static boolean shouldSkipServerEndpointVerification(Map<String, String> gflags) {
    return gflags.getOrDefault(VERIFY_SERVER_ENDPOINT_GFLAG, "true").equalsIgnoreCase("false");
  }

  /**
   * Provider types a FIPS enabled universe can run on.
   *
   * <p>On Kubernetes the database runs from a container image that carries the validated module, so
   * there is no host to prepare. On the rest, the node's OS is put into FIPS mode by the
   * ConfigureFips provisioning module, which fails provisioning rather than leaving a node that
   * only looks FIPS enabled - so the guarantee is that the node was verified in FIPS mode, not that
   * it came from a particular provider. The types left out (docker, local, other) have no node
   * provisioning to hook into.
   */
  private static final Set<CloudType> FIPS_SUPPORTED_PROVIDERS =
      ImmutableSet.of(
          CloudType.kubernetes,
          CloudType.aws,
          CloudType.gcp,
          CloudType.azu,
          CloudType.oci,
          CloudType.onprem);

  private static final Set<String> GFLAGS_FROM_ENV = ImmutableSet.of("fromenv", "tryfromenv");

  private static final String FIPS_GFLAG_ENV_VAR = "FLAGS_" + OPENSSL_REQUIRE_FIPS;

  // Both keep "FIPS enabled universe", which clients and tests match on.
  private static final String FIPS_GFLAG_REQUIRED =
      "A FIPS enabled universe needs " + OPENSSL_REQUIRE_FIPS + " set to true or left unset";
  private static final String FIPS_GFLAG_FROM_ENV =
      "A FIPS enabled universe cannot read " + OPENSSL_REQUIRE_FIPS + " from the environment";

  private static final Pattern HELM_EXTRA_ENV_NAME =
      Pattern.compile("(^|\\.)extraEnv\\[\\d+\\]\\.name$");

  /**
   * Make sure FIPS related GFlags are not overridden, and that the provider is one whose nodes can
   * be put into FIPS mode.
   *
   * @param fipsEnabled
   */
  public static void validateFipsCompliancy(
      UniverseDefinitionTaskParams.UserIntent userIntent, boolean fipsEnabled) {
    if (fipsEnabled) {
      Set<CloudType> nonSupported =
          userIntent.getAllCloudTypes().stream()
              .filter(ct -> !FIPS_SUPPORTED_PROVIDERS.contains(ct))
              .collect(Collectors.toSet());
      if (!nonSupported.isEmpty()) {
        throw new PlatformServiceException(
            BAD_REQUEST,
            String.format(
                "FIPS compliant universes are not supported on provider(s): %s", nonSupported));
      }
      getUserGFlagMaps(userIntent).forEach(GFlagsUtil::checkFipsGFlagNotDisabled);
      validateHelmOverridesGFlags(
          userIntent.universeOverrides, userIntent.azOverrides, fipsEnabled);
    }
  }

  /** Validates the values of the gflags a user intent sets, in gflags and in K8s overrides. */
  public static void validateGFlagValues(UniverseDefinitionTaskParams.UserIntent userIntent) {
    getUserGFlagMaps(userIntent).values().forEach(GFlagsUtil::checkNoLineBreaks);
    validateHelmOverridesGFlags(
        userIntent.universeOverrides, userIntent.azOverrides, false /* fipsEnabled */);
  }

  /** A user intent's gflag maps, keyed by where they come from, for error messages. */
  private static Map<String, Map<String, String>> getUserGFlagMaps(
      UniverseDefinitionTaskParams.UserIntent userIntent) {
    Map<String, Map<String, String>> result = new LinkedHashMap<>();
    if (userIntent.specificGFlags == null) {
      // Create still accepts the deprecated maps and converts them to specificGFlags only after
      // the checks run.
      result.put("master gflags", userIntent.masterGFlags);
      result.put("tserver gflags", userIntent.tserverGFlags);
    } else if (!userIntent.specificGFlags.isInheritFromPrimary()) {
      Collection<UUID> azUuids = new ArrayList<>(Collections.singletonList(null));
      if (userIntent.specificGFlags.getPerAZ() != null) {
        azUuids.addAll(userIntent.specificGFlags.getPerAZ().keySet());
      }
      for (UUID azUuid : azUuids) {
        String az =
            azUuid == null
                ? ""
                : " of AZ "
                    + AvailabilityZone.maybeGet(azUuid)
                        .map(AvailabilityZone::getCode)
                        .orElse(azUuid.toString());
        result.put(
            "master gflags" + az, userIntent.specificGFlags.getGFlags(azUuid, ServerType.MASTER));
        result.put(
            "tserver gflags" + az, userIntent.specificGFlags.getGFlags(azUuid, ServerType.TSERVER));
      }
    }
    return result;
  }

  /**
   * useNodeToNodeClientCerts owns node_to_node_encryption_use_client_certificates, so the gflag
   * can't be set by hand, except to false on a universe without it; while it is on, the identity
   * checks the chart's client cert can't pass stay off.
   */
  public static void validateNodeToNodeClientCerts(
      UniverseDefinitionTaskParams.UserIntent userIntent, boolean useClientCerts) {
    getUserGFlagMaps(userIntent)
        .values()
        .forEach(gflags -> checkClientCertGFlags(gflags, "", useClientCerts));
    validateNodeToNodeClientCertsOfHelmOverrides(
        userIntent.universeOverrides, userIntent.azOverrides, useClientCerts);
  }

  /** As above for helm overrides. */
  public static void validateNodeToNodeClientCertsOfHelmOverrides(
      String universeOverrides, Map<String, String> azOverrides, boolean useClientCerts) {
    List<String> overrides = new ArrayList<>();
    overrides.add(universeOverrides);
    if (azOverrides != null) {
      overrides.addAll(azOverrides.values());
    }
    for (String overridesYaml : overrides) {
      Map<String, String> flatOverrides = flattenHelmOverrides(overridesYaml);
      checkClientCertGFlags(flatOverrides, "gflags.master.", useClientCerts);
      checkClientCertGFlags(flatOverrides, "gflags.tserver.", useClientCerts);
    }
  }

  private static void checkClientCertGFlags(
      @Nullable Map<String, String> gflags, String prefix, boolean useClientCerts) {
    if (gflags == null) {
      return;
    }
    // false is allowed where it changes nothing, so universes that set it before this check keep
    // passing edits and gflags upgrades.
    String value = gflags.get(prefix + USE_CLIENT_CERTIFICATES);
    if (value != null && (useClientCerts || !"false".equalsIgnoreCase(value))) {
      throw new PlatformServiceException(
          BAD_REQUEST,
          String.format(
              "Don't set %s; YugabyteDB Anywhere sets it from useNodeToNodeClientCerts, set at"
                  + " universe creation or by the enable node-to-node client certificates upgrade."
                  + " Remove it with a gflags upgrade.",
              USE_CLIENT_CERTIFICATES));
    }
    if (useClientCerts
        && (StringUtils.isNotBlank(gflags.get(prefix + NODE_TO_NODE_REQUIRED_UID))
            || "true".equalsIgnoreCase(gflags.get(prefix + VERIFY_CLIENT_ENDPOINT)))) {
      throw new PlatformServiceException(
          BAD_REQUEST,
          String.format(
              "useNodeToNodeClientCerts doesn't support %s or %s: YugabyteDB Anywhere's"
                  + " client certificate matches neither",
              NODE_TO_NODE_REQUIRED_UID, VERIFY_CLIENT_ENDPOINT));
    }
  }

  /**
   * @param source where the gflags come from, as in "the tserver gflags of AZ az-1"
   */
  public static void checkFipsGFlagNotDisabled(
      String source, @Nullable Map<String, String> gflags) {
    if (gflags == null) {
      return;
    }
    if (gflags.containsKey(OPENSSL_REQUIRE_FIPS)
        && !"true".equals(gflags.get(OPENSSL_REQUIRE_FIPS))) {
      throw new PlatformServiceException(
          BAD_REQUEST,
          String.format(
              "%s, but the %s set it to %s.",
              FIPS_GFLAG_REQUIRED, source, gflags.get(OPENSSL_REQUIRE_FIPS)));
    }
    String fromEnvFlag = getFipsGFlagFromEnvFlag(gflags);
    if (fromEnvFlag != null) {
      throw new PlatformServiceException(
          BAD_REQUEST,
          String.format(
              "%s, but %s in the %s lists it.", FIPS_GFLAG_FROM_ENV, fromEnvFlag, source));
    }
  }

  /**
   * The gflags library's fromenv and tryfromenv take a list of gflags to read from FLAGS_<name>
   * environment variables, a way to set the FIPS gflag without its own key. Returns the one that
   * lists it, if any.
   */
  @Nullable
  private static String getFipsGFlagFromEnvFlag(Map<String, String> gflags) {
    return GFLAGS_FROM_ENV.stream()
        .filter(
            flag ->
                gflags.get(flag) != null
                    && Arrays.stream(gflags.get(flag).split(","))
                        .anyMatch(name -> name.trim().equals(OPENSSL_REQUIRE_FIPS)))
        .findFirst()
        .orElse(null);
  }

  /**
   * Each gflag is written to the server's flagfile as one --name=value line, so a line break in a
   * name or value adds a line of its own, which can override a gflag YBA sets.
   */
  public static void checkNoLineBreaks(@Nullable Map<String, String> gflags) {
    if (gflags == null) {
      return;
    }
    gflags.forEach(
        (name, value) -> {
          if (StringUtils.containsAny(name, "\r\n")
              || (value != null && StringUtils.containsAny(value, "\r\n"))) {
            throw new PlatformServiceException(
                BAD_REQUEST, String.format("GFlag %s cannot contain a line break", name.trim()));
          }
        });
  }

  /**
   * gflags reads a dash in a flag name as an underscore, and YBA passes names to the DB as typed,
   * so {@code ycql-ldap-bind-passwd} sets {@code ycql_ldap_bind_passwd}. Compare gflag names, such
   * as against the sensitive gflags, by this spelling.
   */
  public static String canonicalGFlagName(String name) {
    return name.replace('-', '_');
  }

  /**
   * A new cluster, in a new universe or added to one, has no stored value to put back in place of
   * REDACTED, so a gflag copied from an API response would otherwise be applied and stored as the
   * literal token. Checks the same gflags as mergeSensitiveGFlags: the version's sensitive gflags,
   * which must not contain REDACTED, and ysql_hba_conf_csv, which must not contain it anywhere.
   * Other gflags may contain the word. Kubernetes overrides get the same check from
   * KubernetesOverridesRedactor.restore with nothing stored.
   */
  public static void checkNoRedactedGFlagsOnCreate(
      UniverseDefinitionTaskParams.UserIntent userIntent,
      String ybSoftwareVersion,
      GFlagsValidation gFlagsValidation) {
    if (!RedactingService.isGFlagsSensitiveDataApiRedactionEnabled()) {
      return;
    }
    Set<String> redactedGFlags =
        new HashSet<>(
            RedactingService.getSensitiveGflagsForRedaction(ybSoftwareVersion, gFlagsValidation));
    redactedGFlags.add(YSQL_HBA_CONF_CSV);
    for (Map.Entry<String, Map<String, String>> gflags : getUserGFlagMaps(userIntent).entrySet()) {
      if (gflags.getValue() == null) {
        continue;
      }
      for (Map.Entry<String, String> gflag : gflags.getValue().entrySet()) {
        if (redactedGFlags.contains(canonicalGFlagName(gflag.getKey()))
            && RedactingService.isGFlagRedacted(gflag.getValue())) {
          throw new PlatformServiceException(
              BAD_REQUEST,
              String.format(
                  "GFlag %s in %s contains %s: a new cluster has no stored value to restore it"
                      + " from. Submit the actual value.",
                  gflag.getKey(), gflags.getKey(), RedactingService.SECRET_REPLACEMENT));
        }
      }
    }
    KubernetesOverridesRedactor.restore(
        null, userIntent.universeOverrides, "Kubernetes universe overrides");
    KubernetesOverridesRedactor.restoreAz(null, userIntent.azOverrides);
  }

  /**
   * Replaces the gflags of each cluster the universe already has with its stored gflags. Only the
   * gflags and resize APIs apply gflags to the nodes; any other API that stored request gflags
   * would leave YBA's record out of step with the nodes, or apply them only to the nodes it
   * touches. Clusters not stored yet, such as a read replica being added, keep the request's
   * gflags.
   */
  public static void keepStoredGFlags(List<Cluster> clusters, Universe universe) {
    if (clusters == null || universe == null || universe.getUniverseDetails() == null) {
      return;
    }
    for (Cluster cluster : clusters) {
      Cluster stored = universe.getUniverseDetails().getClusterByUuid(cluster.uuid);
      if (cluster.userIntent == null
          || stored == null
          || stored.userIntent == null
          || cluster == stored) {
        continue;
      }
      UserIntent src = stored.userIntent;
      UserIntent dst = cluster.userIntent;
      if (!Objects.equals(
              MapUtils.emptyIfNull(dst.masterGFlags), MapUtils.emptyIfNull(src.masterGFlags))
          || !Objects.equals(
              MapUtils.emptyIfNull(dst.tserverGFlags), MapUtils.emptyIfNull(src.tserverGFlags))
          || !Objects.equals(dst.specificGFlags, src.specificGFlags)) {
        // No values: they may be secrets.
        log.warn(
            "Ignoring gflags in the request for cluster {} of universe {}: change gflags through"
                + " the gflags upgrade API",
            cluster.uuid,
            universe.getUniverseUUID());
      }
      dst.masterGFlags = src.masterGFlags == null ? null : new HashMap<>(src.masterGFlags);
      dst.tserverGFlags = src.tserverGFlags == null ? null : new HashMap<>(src.tserverGFlags);
      dst.specificGFlags = src.specificGFlags == null ? null : src.specificGFlags.clone();
    }
  }

  /**
   * Kubernetes helm overrides carry gflags too (gflags.master and gflags.tserver in the values) and
   * are merged over the gflags YBA generates, so they could inject gflag lines or, on a FIPS
   * universe, turn the FIPS gflag off where the gflags API refuses to.
   */
  public static void validateHelmOverridesGFlags(
      String universeOverrides, Map<String, String> azOverrides, boolean fipsEnabled) {
    Map<String, String> overrides = new LinkedHashMap<>();
    overrides.put("Kubernetes universe overrides", universeOverrides);
    if (azOverrides != null) {
      azOverrides.forEach((az, yaml) -> overrides.put("Kubernetes overrides of AZ " + az, yaml));
    }
    for (Map.Entry<String, String> entry : overrides.entrySet()) {
      String overridesYaml = entry.getValue();
      Map<String, String> flatOverrides;
      try {
        flatOverrides = flattenHelmOverrides(overridesYaml);
      } catch (PlatformServiceException e) {
        if (fipsEnabled) {
          throw e;
        }
        // Left to the overrides validation; helm cannot render gflags from them either.
        continue;
      }
      validateHelmValuesGFlags(flatOverrides, fipsEnabled, entry.getKey());
    }
  }

  /**
   * Same checks as {@link #validateHelmOverridesGFlags} on flattened helm values, for the values a
   * task renders.
   */
  public static void validateHelmValuesGFlags(
      Map<String, String> flatValues, boolean fipsEnabled, String source) {
    for (String server : List.of("master", "tserver")) {
      String prefix = "gflags." + server + ".";
      Map<String, String> gflags = new HashMap<>();
      flatValues.forEach(
          (key, value) -> {
            if (key.startsWith(prefix)) {
              gflags.put(key.substring(prefix.length()), value);
            }
          });
      checkNoLineBreaks(gflags);
      if (!fipsEnabled) {
        continue;
      }
      checkFipsGFlagNotDisabled(String.format("%s (gflags.%s)", source, server), gflags);
    }
    if (fipsEnabled) {
      flatValues.forEach(
          (key, value) -> {
            if (HELM_EXTRA_ENV_NAME.matcher(key).find() && FIPS_GFLAG_ENV_VAR.equals(value)) {
              throw new PlatformServiceException(
                  BAD_REQUEST,
                  String.format(
                      "%s, but the %s set environment variable %s (%s).",
                      FIPS_GFLAG_FROM_ENV, source, FIPS_GFLAG_ENV_VAR, key));
            }
          });
    }
  }

  /** Returns the HBA gflags set in kubernetes helm overrides, keyed by AZ and override path. */
  public static Map<String, String> getYsqlHbaHelmOverrides(
      @Nullable String universeOverrides, @Nullable Map<String, String> azOverrides) {
    Map<String, String> overridesByScope = new HashMap<>();
    overridesByScope.put("", universeOverrides);
    if (azOverrides != null) {
      overridesByScope.putAll(azOverrides);
    }
    Map<String, String> result = new HashMap<>();
    overridesByScope.forEach(
        (scope, overridesYaml) -> {
          Map<String, String> flatOverrides = flattenHelmOverrides(overridesYaml);
          for (String server : List.of("master", "tserver")) {
            for (String gflag : YSQL_HBA_GFLAGS) {
              String path = "gflags." + server + "." + gflag;
              if (StringUtils.isNotBlank(flatOverrides.get(path))) {
                result.put(scope + "/" + path, flatOverrides.get(path));
              }
            }
          }
        });
    return result;
  }

  private static Map<String, String> flattenHelmOverrides(@Nullable String overridesYaml) {
    try {
      return HelmUtils.flattenMap(HelmUtils.convertYamlToMap(overridesYaml));
    } catch (Exception e) {
      // Overrides that cannot be read cannot be checked, so they are not accepted either.
      throw new PlatformServiceException(
          BAD_REQUEST, "Kubernetes overrides are not valid YAML: " + e.getMessage());
    }
  }

  /**
   * Checks consistency between gflags and userIntent. Throws PlatformServiceException if any
   * problems are found.
   *
   * @param userIntent
   */
  public static void checkGflagsAndIntentConsistency(
      UniverseDefinitionTaskParams.UserIntent userIntent) {

    if (!userIntent.enableYSQLAuth
        && !getYsqlHbaHelmOverrides(userIntent.universeOverrides, userIntent.azOverrides)
            .isEmpty()) {
      throw new PlatformServiceException(BAD_REQUEST, YSQL_HBA_REQUIRES_AUTH_ERROR);
    }

    if (userIntent.specificGFlags != null && userIntent.specificGFlags.isInheritFromPrimary()) {
      return;
    }

    Map<String, String> masterGFlags = userIntent.masterGFlags;
    Map<String, String> tserverGFlags = userIntent.tserverGFlags;

    if (userIntent.specificGFlags != null
        && userIntent.specificGFlags.getPerProcessFlags() != null) {
      masterGFlags =
          userIntent
              .specificGFlags
              .getPerProcessFlags()
              .value
              .getOrDefault(UniverseTaskBase.ServerType.MASTER, new HashMap<>());
      tserverGFlags =
          userIntent
              .specificGFlags
              .getPerProcessFlags()
              .value
              .getOrDefault(UniverseTaskBase.ServerType.TSERVER, new HashMap<>());
    }

    validateGflagsAgainstIntent(
        masterGFlags, MASTER_GFLAG_TO_INTENT_ACCESSOR, userIntent, "Master");
    validateGflagsAgainstIntent(
        tserverGFlags, TSERVER_GFLAG_TO_INTENT_ACCESSOR, userIntent, "Tserver");

    if (!userIntent.enableYSQLAuth) {
      List<Map<String, String>> allGFlags =
          new ArrayList<>(Arrays.asList(masterGFlags, tserverGFlags));
      if (userIntent.specificGFlags != null && userIntent.specificGFlags.getPerAZ() != null) {
        userIntent.specificGFlags.getPerAZ().values().stream()
            .filter(Objects::nonNull)
            .forEach(azFlags -> allGFlags.addAll(azFlags.value.values()));
      }
      if (allGFlags.stream().anyMatch(GFlagsUtil::containsYsqlHbaGFlags)) {
        throw new PlatformServiceException(BAD_REQUEST, YSQL_HBA_REQUIRES_AUTH_ERROR);
      }
    }
  }

  private static void validateGflagsAgainstIntent(
      Map<String, String> gflags,
      Map<String, StringIntentAccessor> gflagToIntentAccessor,
      UniverseDefinitionTaskParams.UserIntent userIntent,
      String serverTypeName) {

    if (gflags == null) return;

    gflagToIntentAccessor.forEach(
        (gflagKey, accessor) -> {
          if (gflags.containsKey(gflagKey)) {
            String gflagVal = gflags.get(gflagKey);
            String intentVal = accessor.strGetter().apply(userIntent);
            if (!gflagVal.equalsIgnoreCase(intentVal)) {
              throw new PlatformServiceException(
                  BAD_REQUEST,
                  String.format(
                      "%s G-Flag value '%s' for '%s' is not compatible with intent value '%s'",
                      serverTypeName, gflagVal, gflagKey, intentVal));
            }
          }
        });
  }

  /**
   * Process user gflags: 1) merge some CSV gflags. 2) reset gflags that are forbidden to override
   * (if not allowOverrideAll) to the platform value; not removed, since the node agent path passes
   * platform and user gflags merged in one map. 3) check host and port for proxy bind addresses
   * gflags if user specified both.
   *
   * @param node - node details
   * @param userGFlags - glfags specified by user
   * @param platformGFlags - gflags that are generated by platform
   * @param allowOverrideAll - indicates whether we allow user flags to override platform flags
   */
  public static void processUserGFlags(
      NodeDetails node,
      Map<String, String> userGFlags,
      Map<String, String> platformGFlags,
      boolean allowOverrideAll,
      RuntimeConfGetter confGetter,
      AnsibleConfigureServers.Params taskParams) {
    // Values stored before the API checks existed must not reach the flagfile either.
    checkNoLineBreaks(userGFlags);
    String fromEnvFlag = getFipsGFlagFromEnvFlag(userGFlags);
    if ("true".equals(platformGFlags.get(OPENSSL_REQUIRE_FIPS)) && fromEnvFlag != null) {
      throw new PlatformServiceException(
          BAD_REQUEST,
          String.format(
              "%s, but %s in the gflags of node %s lists it.",
              FIPS_GFLAG_FROM_ENV, fromEnvFlag, node.nodeName));
    }
    mergeCSVs(userGFlags, platformGFlags, UNDEFOK, false);
    if (!allowOverrideAll) {
      GFLAGS_FORBIDDEN_TO_OVERRIDE.forEach(
          gflag -> {
            if (userGFlags.containsKey(gflag)
                && platformGFlags.containsKey(gflag)
                && !userGFlags.get(gflag).equals(platformGFlags.get(gflag))) {
              LOG.warn(
                  "Overriding {} in user gflags, values mismatch: user {} platform {}",
                  gflag,
                  userGFlags.get(gflag),
                  platformGFlags.get(gflag));
              userGFlags.put(gflag, platformGFlags.get(gflag));
            }
          });
    }
    // Enforced even with allowOverrideAll: the gflags validators can be bypassed, and a FIPS
    // universe must never run with FIPS off.
    if ("true".equals(platformGFlags.get(OPENSSL_REQUIRE_FIPS))
        && userGFlags.containsKey(OPENSSL_REQUIRE_FIPS)
        && !"true".equals(userGFlags.get(OPENSSL_REQUIRE_FIPS))) {
      LOG.warn(
          "Overriding {}={} with true in user gflags of FIPS universe node {}",
          OPENSSL_REQUIRE_FIPS,
          userGFlags.get(OPENSSL_REQUIRE_FIPS),
          node.nodeName);
      userGFlags.put(OPENSSL_REQUIRE_FIPS, "true");
    }

    if (userGFlags.containsKey(PSQL_PROXY_BIND_ADDRESS)) {
      // If user is changing the port during configure YSQL upgrade, need to use the new port.
      int ysqlPort =
          taskParams.overrideNodePorts
              ? taskParams.communicationPorts.ysqlServerRpcPort
              : node.ysqlServerRpcPort;
      // If connection pooling is enabled, use internalYsqlServerRpcPort for PSQL_PROXY_BIND_ADDRESS
      if (taskParams.enableConnectionPooling) {
        // If user is changing the port during configure YSQL upgrade,
        // need to use the new internalYsqlServerRpcPort.
        // This is required to ensure that the PSQL_PROXY_BIND_ADDRESS is set correctly
        ysqlPort =
            taskParams.overrideNodePorts
                ? taskParams.communicationPorts.internalYsqlServerRpcPort
                : node.internalYsqlServerRpcPort;
      }
      mergeHostAndPort(userGFlags, PSQL_PROXY_BIND_ADDRESS, ysqlPort);
    }
    if (userGFlags.containsKey(CSQL_PROXY_BIND_ADDRESS)) {
      // If user is changing the port during configure YCQL upgrade, need to use the new port.
      int yqlPort =
          taskParams.overrideNodePorts
              ? taskParams.communicationPorts.yqlServerRpcPort
              : node.yqlServerRpcPort;
      mergeHostAndPort(userGFlags, CSQL_PROXY_BIND_ADDRESS, yqlPort);
    }
    if (userGFlags.containsKey(REDIS_PROXY_BIND_ADDRESS)) {
      mergeHostAndPort(userGFlags, REDIS_PROXY_BIND_ADDRESS, node.redisServerRpcPort);
    }
    if (userGFlags.containsKey(YSQL_HBA_CONF_CSV)
        && confGetter.getGlobalConf(GlobalConfKeys.oidcFeatureEnhancements)) {
      /*
       * Preprocess the ysql_hba_conf_csv flag for IdP specific use case.
       * Refer Design Doc:
       * https://docs.google.com/document/d/1SJzZJrAqc0wkXTCuMS7UKi1-5xEuYQKCOOa3QWYpMeM/edit
       */
      processHbaConfFlagIfRequired(node, userGFlags, confGetter, taskParams.getUniverseUUID());
    }
    // Merge the `ysql_hba_conf_csv` post pre-processing the hba conf for jwt if required.
    mergeCSVs(userGFlags, platformGFlags, YSQL_HBA_CONF_CSV, false);
    mergeCSVs(userGFlags, platformGFlags, YSQL_PG_CONF_CSV, true);
    // User entries win over platform defaults, but telemetry entries win over user entries.
    // getYSQLGFlags adds telemetry only with YSQL enabled, so do the same here.
    if (userGFlags.containsKey(YSQL_PG_CONF_CSV) && taskParams.enableYSQL) {
      userGFlags.put(
          YSQL_PG_CONF_CSV,
          overrideWithTelemetryYsqlPgConfCsv(
              userGFlags.get(YSQL_PG_CONF_CSV), getYsqlPgConfCsv(taskParams)));
    }
    mergeCSVs(userGFlags, platformGFlags, ALLOWED_PREVIEW_FLAGS_CSV, true);

    // timestamp_hitory_retention_sec gflag should be max of platform and user values
    processTimestampHistoryRetentionSecGflagIfRequired(userGFlags, platformGFlags);
  }

  public static void processGFlagGroups(
      Map<String, String> userGFlags,
      UserIntent userIntent,
      UniverseTaskBase.ServerType processType) {
    if (processType == null) {
      return;
    }
    if (userIntent.specificGFlags == null) {
      return;
    }
    List<GFlagGroup> gFlagGroups =
        extractGroups(userIntent.specificGFlags.getGflagGroups(), userIntent.ybSoftwareVersion);
    if (gFlagGroups == null) {
      return;
    }
    for (GFlagGroup gFlagGroup : gFlagGroups) {
      GFlagGroup.ServerTypeFlags flags = gFlagGroup.flags;
      if (flags == null) {
        continue;
      }
      Map<String, String> groupGFlags =
          processType == ServerType.MASTER ? flags.masterGFlags : flags.tserverGFlags;
      if (groupGFlags == null) {
        continue;
      }
      groupGFlags.forEach(
          (k, v) -> {
            // If user gflags contains that flag we need to merge.
            if (k.equals(YSQL_PG_CONF_CSV) && userGFlags.containsKey(k)) {
              // Merging while taking precendence for group
              userGFlags.put(k, mergeCSVs(v, userGFlags.get(k), true));
            } else {
              userGFlags.put(k, v);
            }
          });
    }
  }

  /**
   * Checks if there are changes in intent that will lead to gflags change.
   *
   * @param curIntent
   * @param newIntent
   * @return true if any changes are found.
   */
  public static boolean checkGFlagsByIntentChange(
      UniverseDefinitionTaskParams.UserIntent curIntent,
      UniverseDefinitionTaskParams.UserIntent newIntent) {
    for (StringIntentAccessor acc : GFLAG_TO_INTENT_ACCESSOR.values()) {
      if (!Objects.equals(acc.strGetter().apply(curIntent), acc.strGetter().apply(newIntent))) {
        return true;
      }
    }
    return false;
  }

  /**
   * Trying to synchronize certain gflags to user intent
   *
   * @param gflags
   * @param userIntent
   * @return true if any changes were applied
   */
  public static boolean syncGflagsToIntent(
      Map<String, String> gflags, UniverseDefinitionTaskParams.UserIntent userIntent) {
    AtomicBoolean result = new AtomicBoolean(false);
    GFLAG_TO_INTENT_ACCESSOR.forEach(
        (gflagKey, accessor) -> {
          if (gflags.containsKey(gflagKey)) {
            String gflagVal = gflags.get(gflagKey);
            String intentVal = accessor.strGetter().apply(userIntent);
            if (!gflagVal.equalsIgnoreCase(intentVal)) {
              LOG.info("Syncing value {} for {} into UserIntent", gflagVal, gflagKey);
              accessor.strSetter().accept(userIntent, gflagVal);
              result.set(true);
            }
          }
        });
    return result.get();
  }

  /**
   * Copies the intent fields {@link #syncGflagsToIntent} writes. Syncing never resets a field whose
   * flag was removed, so restoring an earlier intent takes this copy.
   */
  public static void copyGFlagSyncedIntentFields(
      UniverseDefinitionTaskParams.UserIntent from, UniverseDefinitionTaskParams.UserIntent to) {
    GFLAG_TO_INTENT_ACCESSOR
        .values()
        .forEach(accessor -> accessor.strSetter().accept(to, accessor.strGetter().apply(from)));
  }

  /** Canonical names of the gflags in {@code from} that {@code to} doesn't have. */
  public static Set<String> getDroppedGFlags(Map<String, String> from, Map<String, String> to) {
    Set<String> dropped =
        from.keySet().stream().map(GFlagsUtil::canonicalGFlagName).collect(Collectors.toSet());
    to.keySet().forEach(name -> dropped.remove(canonicalGFlagName(name)));
    return dropped;
  }

  /**
   * The values that take the given gflags back to their defaults in a running server. Throws if one
   * can't be: the release's metadata leaves out hidden gflags, and the server replaces the default
   * of {@link #GFLAGS_WITH_DEFAULT_COMPUTED_AT_STARTUP}.
   */
  public static Map<String, String> getInMemoryDefaults(
      GFlagsValidation gFlagsValidation,
      String version,
      ServerType serverType,
      Set<String> gflagNames) {
    Map<String, String> defaults = new HashMap<>();
    if (gflagNames.isEmpty()) {
      return defaults;
    }
    try {
      for (GFlagDetails details :
          gFlagsValidation.extractGFlags(version, serverType.name(), false /* mostUsedGFlags */)) {
        if (gflagNames.contains(details.name)
            && details.defaultValue != null
            && !GFLAGS_WITH_DEFAULT_COMPUTED_AT_STARTUP.contains(details.name)) {
          defaults.put(details.name, details.defaultValue);
        }
      }
    } catch (Exception e) {
      log.error("Failed to read the gflags of version {}", version, e);
      throw new PlatformServiceException(
          BAD_REQUEST,
          "Cannot remove gflags without a restart: failed to read the default gflag values of"
              + " version "
              + version);
    }
    Set<String> withoutDefault = new TreeSet<>(gflagNames);
    withoutDefault.removeAll(defaults.keySet());
    if (!withoutDefault.isEmpty()) {
      throw new PlatformServiceException(
          BAD_REQUEST,
          String.format(
              "Cannot remove %s gflags %s without a restart. Instead of rolling back, retry the"
                  + " upgrade, or run it again as a rolling one if that fails. Then remove them"
                  + " with a rolling upgrade.",
              serverType, String.join(", ", withoutDefault)));
    }
    return defaults;
  }

  public static Map<String, String> getBaseGFlags(
      UniverseTaskBase.ServerType serverType,
      UniverseDefinitionTaskParams.Cluster cluster,
      Collection<UniverseDefinitionTaskParams.Cluster> allClusters) {
    return getGFlagsForNode(null, serverType, cluster, allClusters);
  }

  public static Map<String, String> getGFlagsForNode(
      @Nullable NodeDetails node,
      UniverseTaskBase.ServerType serverType,
      UniverseDefinitionTaskParams.Cluster cluster,
      Collection<UniverseDefinitionTaskParams.Cluster> allClusters) {
    return getGFlagsForAZ(node != null ? node.azUuid : null, serverType, cluster, allClusters);
  }

  public static Map<String, String> getGFlagsForAZ(
      @Nullable UUID azUuid,
      UniverseTaskBase.ServerType serverType,
      UniverseDefinitionTaskParams.Cluster cluster,
      Collection<UniverseDefinitionTaskParams.Cluster> allClusters) {
    // We need to always verify that we return a copy from here and not the original map.
    // in case of classic gflags we are making a copy here in this function.
    // in case of specific gflags we are making a copy in the in the getGFlags function that we
    // call.

    UserIntent userIntent = cluster.userIntent;
    UniverseDefinitionTaskParams.Cluster primary =
        allClusters.stream()
            .filter(c -> c.clusterType == UniverseDefinitionTaskParams.ClusterType.PRIMARY)
            .findFirst()
            .orElse(null);
    if (userIntent.specificGFlags != null) {
      if (userIntent.specificGFlags.isInheritFromPrimary()) {
        if (cluster.clusterType == UniverseDefinitionTaskParams.ClusterType.PRIMARY) {
          throw new IllegalStateException("Primary cluster has inherit gflags");
        }
        return getGFlagsForAZ(azUuid, serverType, primary, allClusters);
      }
      Map<String, String> azGFlags = userIntent.specificGFlags.getGFlags(azUuid, serverType);
      if (primary.userIntent.specificGFlags != null
          && primary.userIntent.specificGFlags.getGflagGroups() != null) {
        processGFlagGroups(azGFlags, primary.userIntent, serverType);
      }
      return azGFlags;
    } else {
      if (cluster.clusterType == UniverseDefinitionTaskParams.ClusterType.ASYNC) {
        return getGFlagsForAZ(azUuid, serverType, primary, allClusters);
      }
      Map<String, String> retFlags =
          (serverType == UniverseTaskBase.ServerType.MASTER)
              ? userIntent.masterGFlags
              : userIntent.tserverGFlags;
      if (retFlags == null) {
        retFlags = new HashMap<>();
      }
      return new HashMap<>(retFlags);
    }
  }

  public static Set<String> getChangedGFlags(
      Collection<Cluster> currentClusters,
      Collection<Cluster> updatedClusters,
      Collection<String> candidateGFlags) {
    Set<String> changedGFlags = new TreeSet<>();
    Map<UUID, Cluster> currentClustersByUuid =
        currentClusters.stream()
            .collect(Collectors.toMap(cluster -> cluster.uuid, cluster -> cluster));
    Map<UUID, Cluster> updatedClustersByUuid =
        updatedClusters.stream()
            .collect(Collectors.toMap(cluster -> cluster.uuid, cluster -> cluster));

    Set<UUID> clusterUuids = new HashSet<>(currentClustersByUuid.keySet());
    clusterUuids.addAll(updatedClustersByUuid.keySet());
    for (UUID clusterUuid : clusterUuids) {
      Cluster currentCluster = currentClustersByUuid.get(clusterUuid);
      Cluster updatedCluster = updatedClustersByUuid.get(clusterUuid);

      Set<UUID> azUuids = new HashSet<>();
      azUuids.add(null);
      addPerAZGFlagUuids(azUuids, currentCluster);
      addPerAZGFlagUuids(azUuids, updatedCluster);
      for (UUID azUuid : azUuids) {
        for (ServerType serverType : EnumSet.of(ServerType.MASTER, ServerType.TSERVER)) {
          Map<String, String> currentGFlags =
              currentCluster == null
                  ? Collections.emptyMap()
                  : getGFlagsForAZ(azUuid, serverType, currentCluster, currentClusters);
          Map<String, String> updatedGFlags =
              updatedCluster == null
                  ? Collections.emptyMap()
                  : getGFlagsForAZ(azUuid, serverType, updatedCluster, updatedClusters);
          for (String gflag : candidateGFlags) {
            if (currentGFlags.containsKey(gflag) != updatedGFlags.containsKey(gflag)
                || !Objects.equals(currentGFlags.get(gflag), updatedGFlags.get(gflag))) {
              changedGFlags.add(gflag);
            }
          }
        }
      }
    }
    return changedGFlags;
  }

  public static boolean hasYsqlHbaGFlags(Collection<Cluster> clusters) {
    for (Cluster cluster : clusters) {
      Set<UUID> azUuids = new HashSet<>();
      azUuids.add(null);
      addPerAZGFlagUuids(azUuids, cluster);
      for (UUID azUuid : azUuids) {
        for (ServerType serverType : EnumSet.of(ServerType.MASTER, ServerType.TSERVER)) {
          if (containsYsqlHbaGFlags(getGFlagsForAZ(azUuid, serverType, cluster, clusters))) {
            return true;
          }
        }
      }
    }
    return false;
  }

  private static boolean containsYsqlHbaGFlags(@Nullable Map<String, String> gflags) {
    return gflags != null
        && YSQL_HBA_GFLAGS.stream().anyMatch(gflag -> StringUtils.isNotBlank(gflags.get(gflag)));
  }

  private static void addPerAZGFlagUuids(Set<UUID> azUuids, @Nullable Cluster cluster) {
    if (cluster != null
        && cluster.userIntent.specificGFlags != null
        && cluster.userIntent.specificGFlags.getPerAZ() != null) {
      azUuids.addAll(cluster.userIntent.specificGFlags.getPerAZ().keySet());
    }
  }

  private static String getMountPoints(AnsibleConfigureServers.Params taskParam) {
    if (taskParam.deviceInfo == null) {
      return null;
    }
    if (taskParam.deviceInfo.mountPoints != null) {
      return taskParam.deviceInfo.mountPoints;
    } else if (taskParam.deviceInfo.numVolumes != null
        && !(taskParam.getProvider().getCloudCode() == Common.CloudType.onprem)) {
      List<String> mountPoints = new ArrayList<>();
      for (int i = 0; i < taskParam.deviceInfo.numVolumes; i++) {
        mountPoints.add("/mnt/d" + i);
      }
      return String.join(",", mountPoints);
    }
    return null;
  }

  /**
   * Checks consistency between master and tserver gflags. Throws PlatformServiceException if any
   * contradictory values are found
   *
   * @param masterGFlags
   * @param tserverGFlags
   */
  public static void checkConsistency(
      Map<String, String> masterGFlags, Map<String, String> tserverGFlags) {
    // Only check flags that are valid for both master and tserver (common flags)
    for (String gflagKey : COMMON_GFLAG_TO_INTENT_ACCESSOR.keySet()) {
      if (masterGFlags.containsKey(gflagKey)
          && tserverGFlags.containsKey(gflagKey)
          && !masterGFlags
              .get(gflagKey)
              .trim()
              .equalsIgnoreCase(tserverGFlags.get(gflagKey).trim())) {
        throw new PlatformServiceException(
            BAD_REQUEST,
            String.format(
                "G-Flag value for '%s' is inconsistent between master and tserver ('%s' vs '%s')",
                gflagKey, masterGFlags.get(gflagKey), tserverGFlags.get(gflagKey)));
      }
    }
  }

  public static Map<String, String> trimFlags(Map<String, String> data) {
    Map<String, String> trimData = new HashMap<>();
    for (Map.Entry<String, String> intent : data.entrySet()) {
      String key = intent.getKey();
      String value = intent.getValue();
      trimData.put(key.trim(), value.trim());
    }
    return trimData;
  }

  public static PerProcessFlags trimFlags(PerProcessFlags perProcessFlags) {
    if (perProcessFlags == null) {
      return null;
    }
    if (perProcessFlags.value != null) {
      Map<ServerType, Map<String, String>> trimData = new HashMap<>();
      for (Map.Entry<ServerType, Map<String, String>> entry : perProcessFlags.value.entrySet()) {
        trimData.put(entry.getKey(), trimFlags(entry.getValue()));
      }
      perProcessFlags.value = trimData;
    }
    return perProcessFlags;
  }

  public static SpecificGFlags trimFlags(SpecificGFlags specificGFlags) {
    if (specificGFlags == null) {
      return specificGFlags;
    }
    trimFlags(specificGFlags.getPerProcessFlags());
    if (specificGFlags.getPerAZ() != null) {
      Map<UUID, PerProcessFlags> trimData = new HashMap<>();
      for (Map.Entry<UUID, PerProcessFlags> entry : specificGFlags.getPerAZ().entrySet()) {
        trimData.put(entry.getKey(), trimFlags(entry.getValue()));
      }
      specificGFlags.setPerAZ(trimData);
    }
    return specificGFlags;
  }

  public static String mergeCSVs(String csv1, String csv2, boolean mergeKeyValues) {
    Set<String> existingKeys = new HashSet<>();
    Set<String> records = new LinkedHashSet<>();
    for (String csv : Arrays.asList(csv1, csv2)) {
      for (String entry : parseCSVEntries(csv)) {
        if (mergeKeyValues) {
          Optional<String> key = getKey(entry);
          if (key.isPresent()) {
            if (existingKeys.contains(key.get())) {
              continue;
            }
            existingKeys.add(key.get());
          }
        }
        records.add(entry);
      }
    }
    return printCSVEntries(records);
  }

  private static Optional<String> getKey(String keyValue) {
    if (StringUtils.isEmpty(keyValue)) {
      return Optional.empty();
    }
    int equalIndex = keyValue.indexOf("=");
    if (equalIndex > 0) {
      return Optional.of(keyValue.substring(0, equalIndex).trim());
    }
    return Optional.empty();
  }

  /**
   * Overrides base ysql_pg_conf_csv entries with telemetry ones in place (keys match in any case,
   * as in PostgreSQL) and appends the rest, so an unchanged base keeps its order.
   */
  public static String overrideWithTelemetryYsqlPgConfCsv(String baseCsv, String telemetryCsv) {
    if (StringUtils.isEmpty(telemetryCsv)) {
      return mergeCSVs(StringUtils.defaultString(baseCsv), "", true);
    }
    Map<String, String> telemetryEntries = new LinkedHashMap<>();
    for (String entry : parseCSVEntries(telemetryCsv)) {
      telemetryEntries.putIfAbsent(getCaseInsensitiveKey(entry), entry);
    }
    Set<String> baseKeys = new HashSet<>();
    Set<String> appliedTelemetryKeys = new HashSet<>();
    Set<String> result = new LinkedHashSet<>();
    for (String entry : parseCSVEntries(StringUtils.defaultString(baseCsv))) {
      String telemetryKey = getCaseInsensitiveKey(entry);
      if (telemetryEntries.containsKey(telemetryKey)) {
        if (appliedTelemetryKeys.add(telemetryKey)) {
          result.add(telemetryEntries.get(telemetryKey));
        }
      } else if (baseKeys.add(getKey(entry).orElse(entry))) {
        result.add(entry);
      }
    }
    telemetryEntries.forEach(
        (key, entry) -> {
          if (!appliedTelemetryKeys.contains(key)) {
            result.add(entry);
          }
        });
    return printCSVEntries(result);
  }

  private static String getCaseInsensitiveKey(String entry) {
    return getKey(entry).orElse(entry).toLowerCase(Locale.ROOT);
  }

  private static List<String> parseCSVEntries(String csv) {
    List<String> entries = new ArrayList<>();
    try (CSVParser parser =
        new CSVParser(new StringReader(StringUtils.defaultString(csv)), CSV_FORMAT)) {
      for (CSVRecord record : parser) {
        entries.addAll(record.toList());
      }
    } catch (IOException e) {
      throw new UncheckedIOException("Failed to parse CSV", e);
    }
    return entries;
  }

  private static String printCSVEntries(Collection<String> entries) {
    StringWriter writer = new StringWriter();
    try (CSVPrinter csvPrinter = new CSVPrinter(writer, CSV_FORMAT)) {
      csvPrinter.printRecord(entries);
      csvPrinter.flush();
    } catch (IOException e) {
      throw new UncheckedIOException("Failed to print CSV", e);
    }
    return writer.toString();
  }

  public static void mergeCSVs(
      Map<String, String> userGFlags,
      Map<String, String> platformGFlags,
      String key,
      boolean mergeKeyValues) {
    if (userGFlags.containsKey(key)) {
      String userValue = userGFlags.get(key);
      userGFlags.put(
          key, mergeCSVs(userValue, platformGFlags.getOrDefault(key, ""), mergeKeyValues));
    }
  }

  /**
   * Whether the universe's servers run with its new install gflags. K8s universes created before
   * {@link Universe#K8S_APPLY_NEW_INSTALL_GFLAGS} have them saved but never applied, and applying
   * them later would change running workloads (read committed isolation, cost based optimizer).
   */
  public static boolean areNewInstallGFlagsApplied(Universe universe) {
    return !Util.isKubernetesBasedUniverse(universe)
        || Boolean.parseBoolean(
            universe.getConfig().getOrDefault(Universe.K8S_APPLY_NEW_INSTALL_GFLAGS, "false"));
  }

  /**
   * Adds the universe's new install gflags to the given gflags as defaults: values already in the
   * map win, and ysql_pg_conf_csv entries are merged per key.
   */
  public static void mergeNewInstallGFlags(
      Map<String, String> gflags, Universe universe, ServerType serverType) {
    Map<String, String> newInstallGFlags = universe.getNewInstallGFlags(serverType);
    mergeCSVs(gflags, newInstallGFlags, YSQL_PG_CONF_CSV, true);
    newInstallGFlags.forEach(gflags::putIfAbsent);
  }

  // Extract out the flag names from the undefok gflag.
  public static Set<String> extractUndefokFlags(Map<String, String> gflags) {
    Set<String> undefokFlags = new HashSet<>();
    String undefokValue = gflags.get(UNDEFOK);

    if (StringUtils.isNotBlank(undefokValue)) {
      String[] flagNames = undefokValue.split(",");
      for (String flagName : flagNames) {
        String trimmedFlagName = flagName.trim();
        if (!trimmedFlagName.isEmpty()) {
          undefokFlags.add(trimmedFlagName);
        }
      }
    }

    return undefokFlags;
  }

  private static void mergeHostAndPort(
      Map<String, String> userGFlags, String addressKey, int port) {
    String val = userGFlags.get(addressKey);
    String uriStr = "http://" + val; // adding some arbitrary scheme to parse it as a uri.
    try {
      URI uri = new URI(uriStr);
      if (uri.getPort() != port) {
        LOG.info("Replacing port {} for {} in {} to {}.", uri.getPort(), addressKey, val, port);
        userGFlags.put(addressKey, String.format("%s:%s", uri.getHost(), port));
      }
    } catch (URISyntaxException ex) {
      LOG.warn("Not a uri {}", uriStr);
    }
  }

  // Get max of platform configured value and user set value for
  // "timstamp_history_retention_sec" gflag.
  public static void processTimestampHistoryRetentionSecGflagIfRequired(
      Map<String, String> userGFlags, Map<String, String> platformGFlags) {
    if (userGFlags.containsKey(TIMESTAMP_HISTORY_RETENTION_INTERVAL_SEC)
        && platformGFlags.containsKey(TIMESTAMP_HISTORY_RETENTION_INTERVAL_SEC)) {
      long userTimestampHistoryRetentionGFlag =
          Long.valueOf(userGFlags.get(TIMESTAMP_HISTORY_RETENTION_INTERVAL_SEC));
      long platformTimestampHistoryRetentionGFlag =
          Long.valueOf(platformGFlags.get(TIMESTAMP_HISTORY_RETENTION_INTERVAL_SEC));
      String value =
          Long.toString(
              Math.max(userTimestampHistoryRetentionGFlag, platformTimestampHistoryRetentionGFlag));
      userGFlags.put(TIMESTAMP_HISTORY_RETENTION_INTERVAL_SEC, value);
    }
  }

  public static String updateJwtJWKSPath(
      String hbaConfValue, Path localGflagFilePath, String providerUUID) {
    int jwksIndex = hbaConfValue.indexOf(JWKS_FILE_CONTENT_KEY);
    if (jwksIndex == -1) {
      return hbaConfValue;
    }
    int startIndex = jwksIndex + 5; // Move to the character after "jwks="

    // Find the closing curly brace for the JSON object
    int endIndex = findMatchingClosingBrace(hbaConfValue, startIndex);
    if (endIndex != -1) {
      String jsonNode = hbaConfValue.substring(startIndex, endIndex + 1);
      String fileName = "";
      try {
        fileName = FileUtils.computeHashForAFile(jsonNode, 10);
      } catch (NoSuchAlgorithmException e) {
        LOG.warn("Error generating the hash for a file: ", e);
        // Generate a random string in case of failure.
        fileName = UUID.randomUUID().toString();
      }
      Path localJWKSFilePath = localGflagFilePath.resolve(fileName);
      try {
        Files.write(localJWKSFilePath, jsonNode.getBytes());
      } catch (IOException e) {
        throw new PlatformServiceException(
            INTERNAL_SERVER_ERROR, String.format("JWKS file write failed %s", e.getMessage()));
      }
      String remoteJWKSFilePath = getRemoteGFlagFilesPath(providerUUID) + fileName;
      String jwtJWKSPath = JWT_JWKS_FILE_PATH + "=\"\"" + remoteJWKSFilePath + "\"\"";
      StringBuilder sb = new StringBuilder(hbaConfValue);
      sb.replace(jwksIndex, endIndex + 1, jwtJWKSPath);
      return sb.toString();
    }

    return hbaConfValue;
  }

  public static int findMatchingClosingBrace(String input, int startIndex) {
    // Utility function for forming the complete JSON from a given string.
    // We match the { paranthesis counts to determine the valid Json Object.
    int count = 0;
    for (int i = startIndex; i < input.length(); i++) {
      char c = input.charAt(i);
      if (c == '{') {
        count++;
      } else if (c == '}') {
        count--;
        if (count == 0) {
          return i;
        }
      }
    }
    return -1;
  }

  public static String updateHbaConfValueForJWT(
      String hbaConfValue, Path localGflagFilePath, String providerUUID) {
    List<String> doubleQuotedKeys =
        ImmutableList.of(JWT_AUDIENCES, JWT_ISSUERS, JWT_MATCHING_CLAIM_KEY);
    String updatedHbaConfValue = updateJwtJWKSPath(hbaConfValue, localGflagFilePath, providerUUID);
    for (String key : doubleQuotedKeys) {
      updatedHbaConfValue = processJWTValues(updatedHbaConfValue, key);
    }
    return updatedHbaConfValue;
  }

  public static String processJWTValues(String hbaConfValue, String key) {
    // DB expects the key value to be double double quoted. This utility checks the
    // same & in case they are single quoted wraps them inside double quotes else returns.
    Pattern doubleDoubleQuotePattern = Pattern.compile(key + "\"\".*?\"\"");
    Matcher doubleDoubleQuoteMatcher = doubleDoubleQuotePattern.matcher(hbaConfValue);
    if (doubleDoubleQuoteMatcher.find()) {
      // String contains a double-double-quoted value, return as it is
      return hbaConfValue;
    } else {
      // Wrap the value in double double quotes while handling single quotes
      Pattern pattern = Pattern.compile(key + "\"(.*?)\"");
      Matcher matcher = pattern.matcher(hbaConfValue);
      StringBuffer buffer = new StringBuffer();
      if (matcher.find()) {
        String oldValue = matcher.group(1);
        String replacement =
            Matcher.quoteReplacement(String.format("%s\"\"" + oldValue + "\"\"", key));
        matcher.appendReplacement(buffer, replacement);
      }
      matcher.appendTail(buffer);
      return buffer.toString();
    }
  }

  public static void processHbaConfFlagIfRequired(
      @Nullable NodeDetails node,
      Map<String, String> userFlags,
      RuntimeConfGetter confGetter,
      UUID universeUUID) {
    processHbaConfFlagIfRequired(node, userFlags, confGetter, universeUUID, null);
  }

  public static void processHbaConfFlagIfRequired(
      @Nullable NodeDetails node,
      Map<String, String> userFlags,
      RuntimeConfGetter confGetter,
      UUID universeUUID,
      @Nullable UUID placementUUID) {
    String hbaConfValue = userFlags.get(YSQL_HBA_CONF_CSV);
    Path tmpDirectoryPath =
        FileUtils.getOrCreateTmpDirectory(
            confGetter.getGlobalConf(GlobalConfKeys.ybTmpDirectoryPath));
    Path localGflagFilePath = tmpDirectoryPath;
    if (node != null && node.getNodeUuid() != null) {
      localGflagFilePath = tmpDirectoryPath.resolve(node.getNodeUuid().toString());
    } else if (placementUUID != null) {
      // For k8s universes we will copy the JWKS key to `/tmp/<clusterUUID>`
      localGflagFilePath = tmpDirectoryPath.resolve(placementUUID.toString());
    }
    if (!Files.isDirectory(localGflagFilePath)) {
      try {
        Files.createDirectory(localGflagFilePath);
      } catch (IOException e) {
        LOG.error("Error while creating gflag directory: ", e);
        throw new PlatformServiceException(
            INTERNAL_SERVER_ERROR,
            String.format("Failed to create tmp gflag directory: %s", e.getMessage()));
      }
    }
    Universe universe = Universe.getOrBadRequest(universeUUID);
    UniverseDefinitionTaskParams universeDetails = universe.getUniverseDetails();
    if (placementUUID == null) {
      if (node == null || (node != null && node.placementUuid == null)) {
        throw new PlatformServiceException(
            INTERNAL_SERVER_ERROR,
            String.format(
                "Missing placement information for the node in universe: %s. Can't Continue",
                universeUUID.toString()));
      } else {
        placementUUID = node.placementUuid;
      }
    }
    UserIntent userIntent = universeDetails.getClusterByUuid(placementUUID).userIntent;

    Set<UUID> allProviderUUIDs = userIntent.getAllProviderUUIDs();
    UUID providerUUID;
    if (allProviderUUIDs.size() == 1) {
      providerUUID = allProviderUUIDs.iterator().next();
    } else {
      if (node == null) {
        throw new PlatformServiceException(
            INTERNAL_SERVER_ERROR,
            String.format(
                "Missing node information for multi-provider universe {}. Can't Continue",
                universeUUID.toString()));
      }
      providerUUID = Util.getProviderForNode(node, universe).getUuid();
    }
    String modifiedHbaConfEntries = "";
    // Split the input string at positions where it starts with "host..." or "local"
    String[] hbaConfEntries = hbaConfValue.split("(?i)(?<=\\s|,|\")\\s*(?=host\\w*|local\\b)");

    for (int i = 0; i < hbaConfEntries.length; i++) {
      String hbaConfEntry = hbaConfEntries[i];
      if (hbaConfEntry.isEmpty()) {
        continue;
      }
      hbaConfEntry.trim();
      if (hbaConfEntry.contains(JWT_AUTH)) {
        StringBuilder modifiedHbaConfEntry = new StringBuilder();
        if (i != 0 && !hbaConfEntries[i - 1].endsWith("\"")) {
          modifiedHbaConfEntry.append("\"");
        }
        modifiedHbaConfEntry.append(
            updateHbaConfValueForJWT(hbaConfEntry, localGflagFilePath, providerUUID.toString()));
        if (i != 0 && !hbaConfEntries[i - 1].endsWith("\"")) {
          if (i != hbaConfEntries.length - 1) {
            // Remove the trailing comma
            modifiedHbaConfEntry.setLength(modifiedHbaConfEntry.length() - 1);
          }
          modifiedHbaConfEntry.append("\"");
          if (i != hbaConfEntries.length - 1) {
            // Add the trailing comma
            modifiedHbaConfEntry.append(",");
          }
        }
        modifiedHbaConfEntries += modifiedHbaConfEntry.toString();
      } else {
        modifiedHbaConfEntries += hbaConfEntry;
      }
    }
    userFlags.put(YSQL_HBA_CONF_CSV, modifiedHbaConfEntries);
  }

  /**
   * Checks if provided user gflags have conflicts with default gflags and returns error if true.
   *
   * @param node node for which we are generating default glfags.
   * @param taskParams task params for node.
   * @param userIntent current user intent.
   * @param universe to check.
   * @param userGFlags provider user gflags.
   * @param confGetter
   * @return
   */
  public static String checkForbiddenToOverride(
      NodeDetails node,
      AnsibleConfigureServers.Params taskParams,
      UniverseDefinitionTaskParams.UserIntent userIntent,
      Universe universe,
      Map<String, String> userGFlags,
      RuntimeConfGetter confGetter) {
    boolean useHostname =
        universe.getUniverseDetails().getPrimaryCluster().userIntent.useHostname
            || !isIpAddress(node.cloudInfo.private_ip);

    Map<String, String> platformGFlags =
        getAllDefaultGFlags(taskParams, universe, userIntent, useHostname, confGetter);
    for (String gflag : GFLAGS_FORBIDDEN_TO_OVERRIDE) {
      if (userGFlags.containsKey(gflag)
          && platformGFlags.containsKey(gflag)
          && !userGFlags.get(gflag).equals(platformGFlags.get(gflag))) {
        return String.format(
            "Node %s: value %s for %s is conflicting with autogenerated value %s",
            node.nodeName, userGFlags.get(gflag), gflag, platformGFlags.get(gflag));
      }
    }
    return null;
  }

  /**
   * Checks the preview flags in the user-provided gflags map against the allowed preview flags.
   *
   * @param userGFlags The map of user-provided gflags.
   * @param ybSoftwareVersion The version of the YB software.
   * @param serverType The type of server.
   * @param gFlagsValidation The gflags validation object.
   * @return A string indicating any issues with the preview flags, or null if there are no issues.
   * @throws IOException If an I/O error occurs.
   */
  public static String checkPreviewGFlags(
      Map<String, String> userGFlags,
      String ybSoftwareVersion,
      ServerType serverType,
      GFlagsValidation gFlagsValidation)
      throws IOException {
    if (MapUtils.isEmpty(userGFlags)) {
      return null;
    }
    List<String> previewGFlags = new ArrayList<>();
    for (String key : userGFlags.keySet()) {
      Optional<GFlagDetails> gflagDetails =
          gFlagsValidation.getGFlagDetails(ybSoftwareVersion, serverType.name(), key);
      if (gflagDetails.isPresent()
          && gflagDetails.get().tags != null
          && gflagDetails.get().tags.contains("preview")) {
        previewGFlags.add(key);
      }
    }
    if (previewGFlags.size() == 0) {
      return null;
    }
    String previewFlagsString = String.join(",", previewGFlags);
    String allowedPreviewFlags = userGFlags.get(ALLOWED_PREVIEW_FLAGS_CSV);
    if (StringUtils.isEmpty(allowedPreviewFlags)) {
      return String.format(
          "Universe has %s preview flags (%s) but %s is empty",
          serverType, previewFlagsString, ALLOWED_PREVIEW_FLAGS_CSV);
    }

    List<String> allowedPreviewFlagsList =
        (Arrays.asList(allowedPreviewFlags.split(",")))
            .stream().map(String::trim).collect(Collectors.toList());
    List<String> previewExcludedFlags = new ArrayList<>();
    for (String previewFlag : previewGFlags) {
      if (!allowedPreviewFlagsList.contains(previewFlag)) {
        previewExcludedFlags.add(previewFlag);
      }
    }

    if (!previewExcludedFlags.isEmpty()) {
      String previewExcludedFlagsString = String.join(",", previewExcludedFlags);
      return String.format(
          "Universe has %s preview flags (%s) but (%s) are not set in %s : (%s)",
          serverType,
          previewFlagsString,
          previewExcludedFlagsString,
          ALLOWED_PREVIEW_FLAGS_CSV,
          allowedPreviewFlags);
    }
    return null;
  }

  /**
   * Checks the preview GFlags on specific GFlags.
   *
   * @param specificGFlags The specific GFlags to check.
   * @param gFlagsValidation The GFlags validation object.
   * @param ybSoftwareVersion The YB software version.
   * @return An error message if any of the preview GFlags are invalid, otherwise null.
   * @throws IOException If an I/O error occurs.
   */
  public static String checkPreviewGFlagsOnSpecificGFlags(
      SpecificGFlags specificGFlags, GFlagsValidation gFlagsValidation, String ybSoftwareVersion)
      throws IOException {
    if (specificGFlags == null) {
      return null;
    }
    if (specificGFlags.hasPerAZOverrides()) {
      for (UUID azUUID : specificGFlags.getPerAZ().keySet()) {
        for (ServerType serverType : Arrays.asList(ServerType.MASTER, ServerType.TSERVER)) {
          Map<String, String> perAZGFlags = specificGFlags.getGFlags(azUUID, serverType);
          String errMsg =
              checkPreviewGFlags(perAZGFlags, ybSoftwareVersion, serverType, gFlagsValidation);
          if (errMsg != null) {
            return errMsg;
          }
        }
      }
    } else {
      if (specificGFlags.getPerProcessFlags() != null
          && specificGFlags.getPerProcessFlags().value != null) {
        for (ServerType serverType : Arrays.asList(ServerType.MASTER, ServerType.TSERVER)) {
          Map<String, String> perProcessGFlags =
              specificGFlags.getPerProcessFlags().value.get(serverType);
          String errMsg =
              checkPreviewGFlags(perProcessGFlags, ybSoftwareVersion, serverType, gFlagsValidation);
          if (errMsg != null) {
            return errMsg;
          }
        }
      }
    }
    return null;
  }

  public static void removeGFlag(
      UniverseDefinitionTaskParams.UserIntent userIntent,
      String gflagKey,
      UniverseTaskBase.ServerType... serverTypes) {
    if (userIntent.specificGFlags != null) {
      userIntent.specificGFlags.removeGFlag(gflagKey, serverTypes);
    } else {
      for (UniverseTaskBase.ServerType serverType : serverTypes) {
        switch (serverType) {
          case MASTER:
            userIntent.masterGFlags.remove(gflagKey);
            break;
          case TSERVER:
            userIntent.tserverGFlags.remove(gflagKey);
            break;
        }
      }
    }
  }

  private interface StringIntentAccessor {
    Function<UniverseDefinitionTaskParams.UserIntent, String> strGetter();

    BiConsumer<UniverseDefinitionTaskParams.UserIntent, String> strSetter();
  }

  private static StringIntentAccessor boolAccessor(
      Function<UniverseDefinitionTaskParams.UserIntent, Boolean> getter,
      BiConsumer<UniverseDefinitionTaskParams.UserIntent, Boolean> setter) {
    return new StringIntentAccessor() {
      @Override
      public Function<UniverseDefinitionTaskParams.UserIntent, String> strGetter() {
        return (intent) -> getter.apply(intent).toString();
      }

      @Override
      public BiConsumer<UniverseDefinitionTaskParams.UserIntent, String> strSetter() {
        return (userIntent, s) -> setter.accept(userIntent, Boolean.valueOf(s));
      }
    };
  }

  public static Set<String> getDeletedGFlags(
      Map<String, String> currentGFlags, Map<String, String> updatedGFlags) {
    return currentGFlags.keySet().stream()
        .filter(flag -> !updatedGFlags.containsKey(flag))
        .collect(Collectors.toSet());
  }

  public static boolean areGflagsInheritedFromPrimary(
      UniverseDefinitionTaskParams.Cluster cluster) {
    if (cluster.clusterType != UniverseDefinitionTaskParams.ClusterType.ASYNC) {
      return false;
    }
    if (cluster.userIntent.specificGFlags == null) {
      return true;
    }
    return cluster.userIntent.specificGFlags.isInheritFromPrimary();
  }

  public static String getLogLinePrefix(QueryLogConfig queryLogConfig, String ysqlPgConfCsv) {
    // Telemetry over user, as in the ysql_pg_conf_csv merge, so the collector uses PG's prefix.
    if (queryLogConfig != null
        && queryLogConfig.getYsqlQueryLogConfig() != null
        && queryLogConfig.getYsqlQueryLogConfig().isEnabled()
        && StringUtils.isNotEmpty(queryLogConfig.getYsqlQueryLogConfig().getLogLinePrefix())) {
      return queryLogConfig.getYsqlQueryLogConfig().getLogLinePrefix();
    }
    return extractLogLinePrefixFromCsv(ysqlPgConfCsv);
  }

  private static String extractLogLinePrefixFromCsv(String pgConfCsv) {
    for (String entry : parseCSVEntries(pgConfCsv)) {
      Matcher matcher = LOG_LINE_PREFIX_PATTERN.matcher(entry);
      if (matcher.matches()) {
        return matcher.group(1);
      }
    }
    return DEFAULT_LOG_LINE_PREFIX;
  }

  public static boolean isYsqlAuthEnabled(Universe universe, NodeDetails node) {
    Map<String, String> gflags =
        GFlagsUtil.getGFlagsForNode(
            node,
            ServerType.TSERVER,
            universe.getUniverseDetails().getPrimaryCluster(),
            universe.getUniverseDetails().clusters);
    return universe.getUniverseDetails().getPrimaryCluster().userIntent.enableYSQLAuth
        || (gflags.containsKey(YSQL_ENABLE_AUTH)
            && gflags.get(YSQL_ENABLE_AUTH).equalsIgnoreCase("true"));
  }

  public static Map<String, String> getActualGFlags(
      NodeDetails nodeDetails,
      ServerType serverType,
      Universe universe,
      boolean inMemory,
      NodeUniverseManager nodeUniverseManager,
      NodeUIApiHelper nodeUIApiHelper,
      boolean cloudEnabled) {
    if (inMemory) {
      try {
        Map<String, String> result = new HashMap<>();
        for (JsonNode flag :
            fetchVarz(nodeDetails, serverType, universe, nodeUIApiHelper, cloudEnabled)) {
          result.put(flag.get("name").asText(), flag.get("value").asText());
        }
        if (nodeUniverseManager != null) {
          nodeUniverseManager.postProcessInMemoryGFlags(result, universe, nodeDetails);
        }
        return result;
      } catch (Exception ignored) {
        log.error("Failed to fetch in memory gflags", ignored);
      }
    } else {
      Provider provider = Util.getProviderForNode(nodeDetails, universe);
      try {
        ShellResponse response =
            nodeUniverseManager.runCommand(
                NodeUniverseContext.of(
                    universe, nodeDetails, ShellProcessContext.builder().build()),
                Arrays.asList(
                    "cat",
                    provider.getYbHome()
                        + "/"
                        + serverType.name().toLowerCase()
                        + "/conf/server.conf"));
        String contents = response.extractRunCommandOutput();
        return parseConfigContents(contents);
      } catch (Exception ignored) {
        log.error("Failed to fetch on disk gflags", ignored);
      }
    }
    return null;
  }

  /**
   * Names of the gflags the process runs with at a non-default value, or null if it can't be read.
   * Goes by the type in /varz, not the value: values are reformatted and sensitive ones masked.
   */
  @Nullable
  public static Set<String> getGFlagsSetInMemory(
      NodeDetails nodeDetails,
      ServerType serverType,
      Universe universe,
      NodeUIApiHelper nodeUIApiHelper,
      boolean cloudEnabled) {
    try {
      Set<String> result = new HashSet<>();
      for (JsonNode flag :
          fetchVarz(nodeDetails, serverType, universe, nodeUIApiHelper, cloudEnabled)) {
        // An AutoFlag is reported as Auto while it is at its default.
        String type = flag.path("type").asText();
        if (!type.equals("Default") && !type.equals("Auto")) {
          result.add(flag.get("name").asText());
        }
      }
      return result;
    } catch (Exception e) {
      log.error("Failed to fetch in memory gflags", e);
      return null;
    }
  }

  private static JsonNode fetchVarz(
      NodeDetails nodeDetails,
      ServerType serverType,
      Universe universe,
      NodeUIApiHelper nodeUIApiHelper,
      boolean cloudEnabled) {
    String ip =
        isUseSecondaryIP(universe, nodeDetails, cloudEnabled)
            ? nodeDetails.cloudInfo.secondary_private_ip
            : nodeDetails.cloudInfo.private_ip;
    int port =
        serverType == UniverseTaskBase.ServerType.MASTER
            ? nodeDetails.masterHttpPort
            : nodeDetails.tserverHttpPort;
    return nodeUIApiHelper.getRequest("http://" + ip + ":" + port + "/api/v1/varz").get("flags");
  }

  public static Map<String, String> parseConfigContents(String contents) {
    Map<String, String> result = new HashMap<>();
    contents
        .lines()
        .forEach(
            line -> {
              // Only a line starting with "--" holds a flag, so comment lines are skipped. The DB
              // reads the value whole, "=" and "#" included, as in ysql_pg_conf_csv=a=b.
              String[] split = line.split("=", 2);
              if (!split[0].trim().startsWith("--")) {
                return;
              }
              String key = split[0].trim().substring(2);
              String val = split.length == 1 ? "" : split[1].trim();
              result.put(key, val);
            });
    return result;
  }

  public static Map<String, String> calculateFinalGFlags(
      NodeDetails node,
      AnsibleConfigureServers.Params taskParams,
      UniverseDefinitionTaskParams.UserIntent userIntent,
      Universe universe,
      Map<String, String> userGFlags,
      Config config,
      RuntimeConfGetter confGetter) {
    boolean useHostname = userIntent.useHostname || !isIpAddress(node.cloudInfo.private_ip);

    Map<String, String> platformGFlags =
        getAllDefaultGFlags(taskParams, universe, userIntent, useHostname, confGetter);

    boolean allowOverrideAll =
        confGetter.getConfForScope(universe, UniverseConfKeys.gflagsAllowUserOverride);
    allowOverrideAll |= config.getBoolean("yb.cloud.enabled");

    Map<String, String> result = new HashMap<>(userGFlags);
    processUserGFlags(node, result, platformGFlags, allowOverrideAll, confGetter, taskParams);
    platformGFlags.forEach(
        (k, v) -> {
          if (!result.containsKey(k)) {
            result.put(k, v);
          }
        });

    return result;
  }

  /**
   * Sensitive gflags in newFlags that still appear as REDACTED (whole value) or contain it (e.g.
   * ldap password inside ysql_hba_conf_csv)
   */
  private static String describeRedactedSensitiveGFlagsInPayload(
      Map<String, String> newFlags, Set<String> sensitiveGFlagNames) {
    if (newFlags == null || newFlags.isEmpty()) {
      return "None (Empty gflags map in request)";
    }
    LinkedHashSet<String> found = new LinkedHashSet<>();
    newFlags.forEach(
        (name, value) -> {
          if (value == null) {
            return;
          }
          String canonicalName = canonicalGFlagName(name);
          boolean redacted =
              canonicalName.equals(YSQL_HBA_CONF_CSV)
                  ? value.contains(RedactingService.SECRET_REPLACEMENT)
                  : sensitiveGFlagNames.contains(canonicalName)
                      && value.equals(RedactingService.SECRET_REPLACEMENT);
          if (redacted) {
            found.add(name);
          }
        });
    return found.isEmpty() ? String.join(", ", sensitiveGFlagNames) : String.join(", ", found);
  }

  // Merges sensitive gflags, preserving actual values when REDACTED is received.
  public static Map<String, String> mergeSensitiveGFlags(
      Map<String, String> existingGFlags,
      Map<String, String> newGFlags,
      GFlagsValidation gFlagsValidation,
      String ybSoftwareVersion) {
    if (newGFlags == null) {
      return null;
    }
    if (existingGFlags == null) {
      existingGFlags = Collections.emptyMap();
    }

    Map<String, String> mergedGFlags = new HashMap<>(newGFlags);

    try {
      Set<String> sensitiveGFlagFields =
          RedactingService.getSensitiveGflagsForRedaction(ybSoftwareVersion, gFlagsValidation);

      for (Map.Entry<String, String> newGFlag : newGFlags.entrySet()) {
        String sensitiveFlag = newGFlag.getKey();
        String canonicalName = canonicalGFlagName(sensitiveFlag);
        if (canonicalName.equals(YSQL_HBA_CONF_CSV)) {
          mergeRedactedYsqlHbaConf(
              existingGFlags, sensitiveFlag, newGFlag.getValue(), mergedGFlags);
          continue;
        }
        if (!sensitiveGFlagFields.contains(canonicalName)) {
          continue;
        }
        String newValue = newGFlag.getValue();
        String existingValue = storedGFlagValue(existingGFlags, sensitiveFlag);

        if (RedactingService.isGFlagRedacted(newValue)) {
          if (existingValue == null) {
            throw new PlatformServiceException(
                BAD_REQUEST,
                sensitiveFlag
                    + " cannot be submitted as "
                    + RedactingService.SECRET_REPLACEMENT
                    + ": the universe stores no value for it in the same place (server type,"
                    + " and AZ for an AZ override) to restore it from."
                    + " Provide the actual value in the request.");
          }
          if (existingValue.equals(RedactingService.SECRET_REPLACEMENT)) {
            throw new PlatformServiceException(
                BAD_REQUEST,
                "The stored value of "
                    + sensitiveFlag
                    + " is already "
                    + RedactingService.SECRET_REPLACEMENT
                    + "; the real value cannot be recovered."
                    + " Provide the actual value in the request.");
          }
          mergedGFlags.put(sensitiveFlag, existingValue);
          LOG.debug(
              "Merged sensitive gflag {}: REDACTED -> preserved existing value", sensitiveFlag);
        }
      }
    } catch (PlatformServiceException e) {
      throw e;
    } catch (Exception e) {
      // Exception here means merging failed and there is risk of writing redacted gflags during
      // gflag upgrade.
      LOG.error("Failure in merging sensitive gflags during gflags upgrade task.", e);
      Set<String> sensitiveForMsg;
      try {
        sensitiveForMsg =
            RedactingService.getSensitiveGflagsForRedaction(ybSoftwareVersion, gFlagsValidation);
      } catch (Exception secondary) {
        LOG.warn(
            "Could not list sensitive gflags while building merge error message; omitting list.",
            secondary);
        sensitiveForMsg = Set.of();
      }
      String redactedInPayload =
          describeRedactedSensitiveGFlagsInPayload(newGFlags, sensitiveForMsg);
      PlatformServiceException pse =
          new PlatformServiceException(
              INTERNAL_SERVER_ERROR,
              "Merging sensitive gflags failed: "
                  + e.getMessage()
                  + ". Provide original (non-REDACTED) values in the request for sensitive gflags"
                  + " that were sent redacted; in this payload they include: "
                  + redactedInPayload
                  + ".");
      pse.initCause(e);
      throw pse;
    }

    return mergedGFlags;
  }

  /** Restores ldapbindpasswd in a ysql_hba_conf_csv that came back with it REDACTED. */
  private static void mergeRedactedYsqlHbaConf(
      Map<String, String> existingGFlags,
      String hbaFlag,
      String newYsqlHbaConf,
      Map<String, String> mergedGFlags) {
    if (!RedactingService.isGFlagRedacted(newYsqlHbaConf)) {
      return;
    }
    String existingYsqlHbaConf = storedGFlagValue(existingGFlags, hbaFlag);
    if (existingYsqlHbaConf == null) {
      throw new PlatformServiceException(
          BAD_REQUEST,
          "ysql_hba_conf_csv cannot be submitted with "
              + RedactingService.SECRET_REPLACEMENT
              + " in ldapbindpasswd: the universe stores no value for it in the same place"
              + " (server type, and AZ for an AZ override) to restore the password from."
              + " Submit the full ysql_hba_conf_csv with the actual ldapbindpasswd.");
    }
    if (existingYsqlHbaConf.contains(RedactingService.SECRET_REPLACEMENT)) {
      throw new PlatformServiceException(
          BAD_REQUEST,
          "The stored ysql_hba_conf_csv already contains "
              + RedactingService.SECRET_REPLACEMENT
              + " in ldapbindpasswd; the real password cannot be recovered."
              + " Submit ysql_hba_conf_csv with the actual ldapbindpasswd.");
    }
    // API responses redact the whole value when the per-password redaction fails, so a value that
    // is only REDACTED stands for the stored one.
    if (newYsqlHbaConf.trim().equals(RedactingService.SECRET_REPLACEMENT)) {
      mergedGFlags.put(hbaFlag, existingYsqlHbaConf);
      return;
    }
    // Redact the YBA metadata's ysql_hba_conf_csv value and compare with user input. Gflags
    // upgrades trim the values they receive, and the stored value may be untrimmed.
    String existingRedacted =
        RedactingService.redactAllLdapBindPasswdHbaFormattedValues(existingYsqlHbaConf);
    if (!existingRedacted.trim().equals(newYsqlHbaConf.trim())) {
      throw new PlatformServiceException(
          BAD_REQUEST,
          "ysql_hba_conf_csv contains "
              + RedactingService.SECRET_REPLACEMENT
              + " in ldapbindpasswd but differs from the stored value in other fields."
              + " To apply HBA changes alongside a new password, submit the full"
              + " ysql_hba_conf_csv with the actual ldapbindpasswd.");
    }
    mergedGFlags.put(hbaFlag, existingYsqlHbaConf);
  }

  /** The stored value of a gflag, under the request's spelling of its name or another spelling. */
  private static String storedGFlagValue(Map<String, String> storedGFlags, String name) {
    if (storedGFlags.containsKey(name)) {
      return storedGFlags.get(name);
    }
    String canonicalName = canonicalGFlagName(name);
    return storedGFlags.entrySet().stream()
        .filter(stored -> canonicalGFlagName(stored.getKey()).equals(canonicalName))
        .findFirst()
        .map(Map.Entry::getValue)
        .orElse(null);
  }

  // Merges sensitive SpecificGFlags, preserving actual values when REDACTED is received.
  public static SpecificGFlags mergeSensitiveSpecificGFlags(
      SpecificGFlags existingSpecificGFlags,
      SpecificGFlags newSpecificGFlags,
      GFlagsValidation gFlagsValidation,
      String ybSoftwareVersion) {
    if (newSpecificGFlags == null) {
      return null;
    }
    if (existingSpecificGFlags == null) {
      existingSpecificGFlags = new SpecificGFlags();
    }

    // Merge per-process flags
    SpecificGFlags mergedSpecificGFlags = newSpecificGFlags.clone();
    if (mergedSpecificGFlags.getPerProcessFlags() != null
        && mergedSpecificGFlags.getPerProcessFlags().value != null) {
      for (Map.Entry<UniverseTaskBase.ServerType, Map<String, String>> entry :
          new ArrayList<>(mergedSpecificGFlags.getPerProcessFlags().value.entrySet())) {
        UniverseTaskBase.ServerType serverType = entry.getKey();
        Map<String, String> newProcessFlags = entry.getValue();
        Map<String, String> existingProcessFlags =
            existingSpecificGFlags.getPerProcessFlags() != null
                ? existingSpecificGFlags.getPerProcessFlags().value.get(serverType)
                : null;

        Map<String, String> mergedProcessFlags =
            mergeSensitiveGFlags(
                existingProcessFlags, newProcessFlags, gFlagsValidation, ybSoftwareVersion);
        mergedSpecificGFlags.getPerProcessFlags().value.put(serverType, mergedProcessFlags);
        if (!Objects.equals(mergedProcessFlags, newProcessFlags)) {
          LOG.debug("Merged sensitive gflags for server type {}", serverType);
        }
      }
    }

    // Merge per-AZ flags
    if (mergedSpecificGFlags.getPerAZ() != null) {
      for (Map.Entry<UUID, SpecificGFlags.PerProcessFlags> entry :
          new ArrayList<>(mergedSpecificGFlags.getPerAZ().entrySet())) {
        UUID azUuid = entry.getKey();
        SpecificGFlags.PerProcessFlags newAZFlags = entry.getValue();
        SpecificGFlags.PerProcessFlags existingAZFlags =
            existingSpecificGFlags.getPerAZ() != null
                ? existingSpecificGFlags.getPerAZ().get(azUuid)
                : null;

        if (newAZFlags == null) {
          mergedSpecificGFlags.getPerAZ().put(azUuid, new SpecificGFlags.PerProcessFlags());
          continue;
        }
        if (newAZFlags.value != null) {
          for (Map.Entry<UniverseTaskBase.ServerType, Map<String, String>> serverEntry :
              new ArrayList<>(newAZFlags.value.entrySet())) {
            UniverseTaskBase.ServerType serverType = serverEntry.getKey();
            Map<String, String> newServerFlags = serverEntry.getValue();
            Map<String, String> existingServerFlags =
                existingAZFlags != null && existingAZFlags.value != null
                    ? existingAZFlags.value.get(serverType)
                    : null;

            Map<String, String> mergedServerFlags =
                mergeSensitiveGFlags(
                    existingServerFlags, newServerFlags, gFlagsValidation, ybSoftwareVersion);
            newAZFlags.value.put(serverType, mergedServerFlags);
            if (!Objects.equals(mergedServerFlags, newServerFlags)) {
              LOG.debug("Merged sensitive gflags for AZ {} server type {}", azUuid, serverType);
            }
          }
        }
      }
    }

    return mergedSpecificGFlags;
  }

  /** Returns a copy with the sensitive values of its per-process and per-AZ gflags redacted. */
  public static SpecificGFlags redactSensitiveSpecificGFlags(
      SpecificGFlags specificGFlags, GFlagsValidation gFlagsValidation, String ybSoftwareVersion) {
    if (specificGFlags == null) {
      return null;
    }
    SpecificGFlags redacted = specificGFlags.clone();
    redactPerProcessFlags(redacted.getPerProcessFlags(), gFlagsValidation, ybSoftwareVersion);
    if (redacted.getPerAZ() != null) {
      redacted
          .getPerAZ()
          .values()
          .forEach(azFlags -> redactPerProcessFlags(azFlags, gFlagsValidation, ybSoftwareVersion));
    }
    return redacted;
  }

  private static void redactPerProcessFlags(
      SpecificGFlags.PerProcessFlags flags,
      GFlagsValidation gFlagsValidation,
      String ybSoftwareVersion) {
    if (flags == null || flags.value == null) {
      return;
    }
    flags.value.replaceAll(
        (serverType, gflags) ->
            RedactingService.redactGFlags(gflags, ybSoftwareVersion, gFlagsValidation));
  }
}
