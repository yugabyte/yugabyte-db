// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.forms;

import static play.mvc.Http.Status.BAD_REQUEST;

import com.fasterxml.jackson.annotation.JsonIgnore;
import com.fasterxml.jackson.annotation.JsonProperty;
import com.yugabyte.yw.common.DeltaEvaluator.DeltaRetainLatest;
import com.yugabyte.yw.common.PlatformServiceException;
import com.yugabyte.yw.models.Users;
import com.yugabyte.yw.models.XClusterConfig;
import com.yugabyte.yw.models.common.YbaApi;
import com.yugabyte.yw.models.helpers.DeviceInfo;
import com.yugabyte.yw.models.helpers.NodeDetails;
import com.yugabyte.yw.models.helpers.TaskType;
import io.swagger.annotations.ApiModel;
import io.swagger.annotations.ApiModelProperty;
import java.lang.reflect.Field;
import java.util.ArrayList;
import java.util.Collections;
import java.util.List;
import java.util.Map;
import java.util.Objects;
import java.util.Set;
import java.util.TreeMap;
import java.util.UUID;
import java.util.stream.Collectors;
import javax.annotation.Nullable;
import lombok.Getter;
import lombok.Setter;

public class UniverseTaskParams extends AbstractTaskParams {
  @ApiModelProperty(
      value =
          "Used only by upgrade tasks. Wait after each master restart, in ms. When not set, YBA"
              + " uses the value stored with the universe, or the runtime config when none is"
              + " stored.",
      required = false)
  @Nullable
  public Integer sleepAfterMasterRestartMillis;

  @ApiModelProperty(
      value =
          "Used only by upgrade tasks. Wait after each tserver restart, in ms. When not set, YBA"
              + " uses the value stored with the universe, or the runtime config when none is"
              + " stored.",
      required = false)
  @Nullable
  public Integer sleepAfterTServerRestartMillis;

  @ApiModel(description = "Communication ports")
  public static class CommunicationPorts {
    public CommunicationPorts() {
      // Set default port values.
      exportToCommunicationPorts(this);
    }

    // Ports that are customizable universe-wide.
    @ApiModelProperty(value = "Master table HTTP port")
    public int masterHttpPort;

    @ApiModelProperty(value = "Master table RCP port")
    public int masterRpcPort;

    @ApiModelProperty(value = "Tablet server HTTP port")
    public int tserverHttpPort;

    @ApiModelProperty(value = "Tablet server RPC port")
    public int tserverRpcPort;

    @ApiModelProperty(value = "Yb controller HTTP port")
    public int ybControllerHttpPort;

    @ApiModelProperty(value = "Yb controller RPC port")
    public int ybControllerrRpcPort;

    @ApiModelProperty(value = "Redis HTTP port")
    public int redisServerHttpPort;

    @ApiModelProperty(value = "Redis RPC port")
    public int redisServerRpcPort;

    @ApiModelProperty(value = "YQL HTTP port")
    public int yqlServerHttpPort;

    @ApiModelProperty(value = "YQL RPC port")
    public int yqlServerRpcPort;

    @ApiModelProperty(value = "YSQL HTTP port")
    public int ysqlServerHttpPort;

    @ApiModelProperty(value = "YSQL RPC port")
    public int ysqlServerRpcPort;

    @ApiModelProperty(value = "Internal YSQL RPC port")
    public int internalYsqlServerRpcPort;

    @ApiModelProperty(value = "Node exporter port")
    public int nodeExporterPort;

    @ApiModelProperty(value = "Otel Collector metrics port")
    public int otelCollectorMetricsPort;

    public static CommunicationPorts exportToCommunicationPorts(NodeDetails node) {
      return exportToCommunicationPorts(new CommunicationPorts(), node);
    }

    public static CommunicationPorts exportToCommunicationPorts(CommunicationPorts portsObj) {
      return exportToCommunicationPorts(portsObj, new NodeDetails());
    }

    public static CommunicationPorts exportToCommunicationPorts(
        CommunicationPorts portsObj, NodeDetails node) {
      portsObj.masterHttpPort = node.masterHttpPort;
      portsObj.masterRpcPort = node.masterRpcPort;
      portsObj.tserverHttpPort = node.tserverHttpPort;
      portsObj.tserverRpcPort = node.tserverRpcPort;
      portsObj.ybControllerHttpPort = node.ybControllerHttpPort;
      portsObj.ybControllerrRpcPort = node.ybControllerRpcPort;
      portsObj.redisServerHttpPort = node.redisServerHttpPort;
      portsObj.redisServerRpcPort = node.redisServerRpcPort;
      portsObj.yqlServerHttpPort = node.yqlServerHttpPort;
      portsObj.yqlServerRpcPort = node.yqlServerRpcPort;
      portsObj.ysqlServerHttpPort = node.ysqlServerHttpPort;
      portsObj.ysqlServerRpcPort = node.ysqlServerRpcPort;
      portsObj.internalYsqlServerRpcPort = node.internalYsqlServerRpcPort;
      portsObj.nodeExporterPort = node.nodeExporterPort;
      portsObj.otelCollectorMetricsPort = node.otelCollectorMetricsPort;

      return portsObj;
    }

    public static void setCommunicationPorts(CommunicationPorts ports, NodeDetails node) {
      node.masterHttpPort = ports.masterHttpPort;
      node.masterRpcPort = ports.masterRpcPort;
      node.tserverHttpPort = ports.tserverHttpPort;
      node.tserverRpcPort = ports.tserverRpcPort;
      node.ybControllerHttpPort = ports.ybControllerHttpPort;
      node.ybControllerRpcPort = ports.ybControllerrRpcPort;
      node.redisServerHttpPort = ports.redisServerHttpPort;
      node.redisServerRpcPort = ports.redisServerRpcPort;
      node.yqlServerHttpPort = ports.yqlServerHttpPort;
      node.yqlServerRpcPort = ports.yqlServerRpcPort;
      node.ysqlServerHttpPort = ports.ysqlServerHttpPort;
      node.ysqlServerRpcPort = ports.ysqlServerRpcPort;
      node.internalYsqlServerRpcPort = ports.internalYsqlServerRpcPort;
      node.nodeExporterPort = ports.nodeExporterPort;
      node.otelCollectorMetricsPort = ports.otelCollectorMetricsPort;
    }

    public static void mergeCommunicationPorts(
        CommunicationPorts ports, ConfigureDBApiParams params) {
      ports.ysqlServerHttpPort = params.communicationPorts.ysqlServerHttpPort;
      ports.ysqlServerRpcPort = params.communicationPorts.ysqlServerRpcPort;
      ports.internalYsqlServerRpcPort = params.communicationPorts.internalYsqlServerRpcPort;
      ports.yqlServerHttpPort = params.communicationPorts.yqlServerHttpPort;
      ports.yqlServerRpcPort = params.communicationPorts.yqlServerRpcPort;
    }

    /**
     * Throws 400 that names each port outside 1-65535 and each set of fields that share a port. A
     * port of 0 is unset and skipped.
     */
    public static void validatePorts(CommunicationPorts ports) {
      Map<String, Integer> values = portValues(ports);
      List<String> errors = new ArrayList<>();
      Map<Integer, List<String>> fieldsByPort = new TreeMap<>();
      for (Map.Entry<String, Integer> e : values.entrySet()) {
        if (e.getValue() < 1 || e.getValue() > 65535) {
          errors.add(e.getKey() + " " + e.getValue() + " must be between 1 and 65535");
        }
        fieldsByPort.computeIfAbsent(e.getValue(), k -> new ArrayList<>()).add(e.getKey());
      }
      fieldsByPort.forEach(
          (port, names) -> {
            if (names.size() > 1) {
              errors.add(String.join(", ", names) + " share port " + port);
            }
          });
      if (!errors.isEmpty()) {
        throw new PlatformServiceException(
            BAD_REQUEST, "Invalid communicationPorts: " + String.join("; ", errors) + ".");
      }
    }

    // The non-zero int port fields of the set, sorted by field name for a stable message.
    private static Map<String, Integer> portValues(CommunicationPorts ports) {
      Map<String, Integer> values = new TreeMap<>();
      Field[] fields = CommunicationPorts.class.getDeclaredFields();
      for (Field field : fields) {
        field.setAccessible(true); // Access private fields if needed
        // Check if the field is of type int
        if (field.getType() == int.class) {
          int value = 0;
          try {
            value = (int) field.getInt(ports);
          } catch (Exception e) {
            // Do nothing and continue.
          }
          if (value != 0) {
            values.put(field.getName(), value);
          }
        }
      }
      return values;
    }

    @Override
    public boolean equals(Object o) {
      if (this == o) return true;
      if (o == null || getClass() != o.getClass()) return false;
      CommunicationPorts ports = (CommunicationPorts) o;
      return masterHttpPort == ports.masterHttpPort
          && masterRpcPort == ports.masterRpcPort
          && tserverHttpPort == ports.tserverHttpPort
          && tserverRpcPort == ports.tserverRpcPort
          && ybControllerHttpPort == ports.ybControllerHttpPort
          && ybControllerrRpcPort == ports.ybControllerrRpcPort
          && redisServerHttpPort == ports.redisServerHttpPort
          && redisServerRpcPort == ports.redisServerRpcPort
          && yqlServerHttpPort == ports.yqlServerHttpPort
          && yqlServerRpcPort == ports.yqlServerRpcPort
          && ysqlServerHttpPort == ports.ysqlServerHttpPort
          && ysqlServerRpcPort == ports.ysqlServerRpcPort
          && internalYsqlServerRpcPort == ports.internalYsqlServerRpcPort
          && nodeExporterPort == ports.nodeExporterPort
          && otelCollectorMetricsPort == ports.otelCollectorMetricsPort;
    }

    @Override
    public int hashCode() {
      return Objects.hash(
          masterHttpPort,
          masterRpcPort,
          tserverHttpPort,
          tserverRpcPort,
          ybControllerHttpPort,
          ybControllerrRpcPort,
          redisServerHttpPort,
          redisServerRpcPort,
          yqlServerHttpPort,
          yqlServerRpcPort,
          ysqlServerHttpPort,
          ysqlServerRpcPort,
          nodeExporterPort,
          otelCollectorMetricsPort);
    }

    @Override
    public String toString() {
      return "CommunicationPorts{"
          + "masterHttpPort="
          + masterHttpPort
          + ", masterRpcPort="
          + masterRpcPort
          + ", tserverHttpPort="
          + tserverHttpPort
          + ", tserverRpcPort="
          + tserverRpcPort
          + ", ybControllerHttpPort="
          + ybControllerHttpPort
          + ", ybControllerrRpcPort="
          + ybControllerrRpcPort
          + ", redisServerHttpPort="
          + redisServerHttpPort
          + ", redisServerRpcPort="
          + redisServerRpcPort
          + ", yqlServerHttpPort="
          + yqlServerHttpPort
          + ", yqlServerRpcPort="
          + yqlServerRpcPort
          + ", ysqlServerHttpPort="
          + ysqlServerHttpPort
          + ", ysqlServerRpcPort="
          + ysqlServerRpcPort
          + ", nodeExporterPort="
          + nodeExporterPort
          + ", otelCollectorMetricsPort="
          + otelCollectorMetricsPort
          + '}';
    }
  }

  @ApiModel(description = "Extra dependencies")
  public static class ExtraDependencies {
    // Flag to install node_exporter on nodes.
    @ApiModelProperty(value = "Install node exporter on nodes")
    public boolean installNodeExporter = true;
  }

  /**
   * @deprecated Replaced by {@link
   *     UniverseDefinitionTaskParams.XClusterInfo#getTargetXClusterConfigs()}, so all the xCluster
   *     related info are in the same JSON object
   */
  @Deprecated
  @ApiModelProperty(value = "The target universe's xcluster replication relationships")
  @JsonProperty(value = "targetXClusterConfigs", access = JsonProperty.Access.READ_ONLY)
  public List<UUID> getTargetXClusterConfigs() {
    if (getUniverseUUID() == null) {
      return new ArrayList<>();
    }
    return XClusterConfig.getByTargetUniverseUUID(getUniverseUUID()).stream()
        .map(xClusterConfig -> xClusterConfig.getUuid())
        .collect(Collectors.toList());
  }

  /**
   * @deprecated Replaced by {@link
   *     UniverseDefinitionTaskParams.XClusterInfo#getSourceXClusterConfigs()}, so all the xCluster
   *     related info are in the same JSON object
   */
  @Deprecated
  @ApiModelProperty(value = "The source universe's xcluster replication relationships")
  @JsonProperty(value = "sourceXClusterConfigs", access = JsonProperty.Access.READ_ONLY)
  public List<UUID> getSourceXClusterConfigs() {
    if (getUniverseUUID() == null) {
      return Collections.emptyList();
    }
    return XClusterConfig.getBySourceUniverseUUID(getUniverseUUID()).stream()
        .map(xClusterConfig -> xClusterConfig.getUuid())
        .collect(Collectors.toList());
  }

  // Which user to run the node exporter service on nodes with
  @ApiModelProperty(value = "Node exporter user")
  public String nodeExporterUser = "prometheus";

  // The primary device info.
  @ApiModelProperty(value = "Device information")
  public DeviceInfo deviceInfo;

  // The universe against which this operation is being executed.
  @ApiModelProperty(value = "Associated universe UUID")
  @Getter
  @Setter
  private UUID universeUUID;

  // Previous version used for task info.
  @ApiModelProperty(value = "Previous software version")
  public String ybPrevSoftwareVersion;

  // This returns true if YBC is enabled irrespective of the installation status.
  // E.g a new universe which is yet to have YBC installed.
  @DeltaRetainLatest @ApiModelProperty @Getter @Setter private boolean enableYbc = false;

  @DeltaRetainLatest @ApiModelProperty @Getter @Setter private String ybcSoftwareVersion = null;

  @ApiModelProperty public boolean installYbc = false;

  // This returns true for existing universes only when YBC is installed.
  @DeltaRetainLatest @ApiModelProperty @Getter @Setter private boolean ybcInstalled = false;

  // Expected version of the universe for operation execution. Set to -1 if an operation should
  // not verify expected version of the universe.
  @ApiModelProperty(
      value = "Expected universe version",
      notes = "The expected version of the universe. Set to -1 to skip version checking.")
  public Integer expectedUniverseVersion;

  // If an AWS backed universe has chosen EBS volume encryption, this will be set to the
  // Amazon Resource Name (ARN) of the CMK to be used to generate data keys for volume encryption
  @ApiModelProperty(value = "Amazon Resource Name (ARN) of the CMK")
  @Getter
  @Setter
  private String cmkArn;

  // Store encryption key provider specific configuration/authorization values
  @ApiModelProperty(value = "Encryption at rest configation")
  public EncryptionAtRestConfig encryptionAtRestConfig = new EncryptionAtRestConfig();

  // The set of nodes that are part of this universe. Should contain nodes in both primary and
  // readOnly clusters.
  @ApiModelProperty(value = "Node details")
  public Set<NodeDetails> nodeDetailsSet = null;

  // A list of ports to configure different parts of YB to listen on.
  @ApiModelProperty(value = "Communication ports")
  public CommunicationPorts communicationPorts = new CommunicationPorts();

  // Dependencies that can be install on nodes or not
  @ApiModelProperty(value = "Extra dependencies")
  public ExtraDependencies extraDependencies = new ExtraDependencies();

  // The user that created the task
  public Users creatingUser;

  public String platformUrl;

  @ApiModelProperty(value = "YbaApi Internal. Run only prechecks during task run")
  @YbaApi(visibility = YbaApi.YbaApiVisibility.INTERNAL, sinceYBAVersion = "2.23.0.0")
  public Boolean runOnlyPrechecks = false;

  public boolean isRunOnlyPrechecks() {
    return Boolean.TRUE.equals(runOnlyPrechecks);
  }

  @Override
  public boolean requestsOnlyPrechecks() {
    return isRunOnlyPrechecks();
  }

  public void setRunOnlyPrechecks(Boolean runOnlyPrechecks) {
    this.runOnlyPrechecks = runOnlyPrechecks;
  }

  @JsonIgnore
  @Override
  public UUID getTargetUuid(TaskType taskType) {
    return getUniverseUUID();
  }
}
