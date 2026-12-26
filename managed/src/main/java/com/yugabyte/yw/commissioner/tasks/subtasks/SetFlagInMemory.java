/*
 * Copyright 2019 YugabyteDB, Inc. and Contributors
 *
 * Licensed under the Polyform Free Trial License 1.0.0 (the "License"); you
 * may not use this file except in compliance with the License. You
 * may obtain a copy of the License at
 *
 *     https://github.com/YugaByte/yugabyte-db/blob/master/licenses/POLYFORM-FREE-TRIAL-LICENSE-1.0.0.txt
 */

package com.yugabyte.yw.commissioner.tasks.subtasks;

import com.fasterxml.jackson.annotation.JsonIgnore;
import com.google.common.net.HostAndPort;
import com.yugabyte.yw.commissioner.BaseTaskDependencies;
import com.yugabyte.yw.commissioner.tasks.UniverseTaskBase.ServerType;
import com.yugabyte.yw.commissioner.tasks.params.ServerSubTaskParams;
import com.yugabyte.yw.common.Util;
import com.yugabyte.yw.common.audit.otel.OtelCollectorUtil;
import com.yugabyte.yw.common.export.TelemetryConfig;
import com.yugabyte.yw.common.gflags.GFlagsUtil;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams.Cluster;
import com.yugabyte.yw.models.Universe;
import com.yugabyte.yw.models.helpers.NodeDetails;
import java.time.Duration;
import java.util.HashMap;
import java.util.Map;
import java.util.Map.Entry;
import java.util.concurrent.CancellationException;
import java.util.function.Supplier;
import javax.annotation.Nullable;
import javax.inject.Inject;
import lombok.extern.slf4j.Slf4j;
import org.apache.commons.lang3.StringUtils;
import org.apache.commons.lang3.exception.ExceptionUtils;
import org.yb.client.YBClientApi;

@Slf4j
public class SetFlagInMemory extends ServerSubTaskBase {

  // The gflag for tserver addresses.
  private static final String TSERVER_MASTER_ADDR_FLAG = "tserver_master_addrs";

  // The gflag for master addresses.
  private static final String MASTER_MASTER_ADDR_FLAG = "master_addresses";

  private static final Duration RETRY_DELAY = Duration.ofSeconds(5);

  // Whether a failed setFlag RPC is retried, and until when.
  private boolean retryRpcFailures;
  private long retryDeadlineMs;

  @Inject
  public SetFlagInMemory(BaseTaskDependencies baseTaskDependencies) {
    super(baseTaskDependencies);
  }

  // Parameters for wait task.
  public static class Params extends ServerSubTaskParams {
    // If the flags need to be forced to update (if it is not marked runtime safe).
    public boolean force = false;

    // The set of flags that need to be updated.
    public Map<String, String> gflags;

    // Flags that the user no longer sets, with the values they have then. They go first: the server
    // refuses an allowed_preview_flags_csv that leaves out a preview flag not at its default.
    @Nullable public Map<String, String> gflagsToReset;

    // If ONLY the masters need to be updated.
    public boolean updateMasterAddrs = false;

    // Supplier for master addresses override which is invoked only when the subtask starts
    // execution.
    @Nullable public Supplier<String> masterAddrsOverride;

    // Log a failure instead of failing the task.
    public boolean ignoreErrors = false;

    @JsonIgnore
    public String getMasterAddrsOverride() {
      String masterAddresses = masterAddrsOverride == null ? null : masterAddrsOverride.get();
      if (StringUtils.isNotBlank(masterAddresses)) {
        log.info("Using the master addresses {} from the override", masterAddresses);
      }
      return masterAddresses;
    }
  }

  @Override
  protected Params taskParams() {
    return (Params) taskParams;
  }

  @Override
  public void run() {
    checkParams();
    retryDeadlineMs = System.currentTimeMillis() + retryTimeout().toMillis();
    try {
      setFlags();
    } catch (RuntimeException e) {
      // Not the SubTaskGroup's ignoreErrors: it runs the later groups but still fails the task.
      // setFlags wraps every client error, so an abort shows up as a cause. hasCause checks only
      // the outer exception.
      if (!taskParams().ignoreErrors
          || ExceptionUtils.indexOfType(e, CancellationException.class) >= 0
          || ExceptionUtils.indexOfType(e, InterruptedException.class) >= 0) {
        throw e;
      }
      log.warn("Ignoring error from {}: {}", getName(), e.getMessage());
    }
  }

  private void setFlags() {
    // Check if secondary IP is present, and if so, use that for the gflag value.
    boolean isTserverTask = taskParams().serverType == ServerType.TSERVER;
    HostAndPort hp = getHostPort();

    Map<String, String> gflags;
    if (taskParams().updateMasterAddrs) {
      String masterAddresses = taskParams().getMasterAddrsOverride();
      if (StringUtils.isBlank(masterAddresses)) {
        masterAddresses = getMasterAddresses(true);
      }
      String flagToSet = isTserverTask ? TSERVER_MASTER_ADDR_FLAG : MASTER_MASTER_ADDR_FLAG;
      gflags = new HashMap<>(Map.of(flagToSet, masterAddresses));
    } else if (taskParams().gflags == null) {
      throw new IllegalArgumentException("Gflags cannot be null during a setFlag operation.");
    } else {
      gflags = new HashMap<>(taskParams().gflags);
    }
    try (YBClientApi client = getClient()) {
      Universe universe = Universe.getOrBadRequest(taskParams().getUniverseUUID());
      // A K8s pod can restart at any time, e.g. when the cluster autoscaler moves it, and comes
      // back on its own; a VM server that is down usually does not. A best-effort push is often
      // to a server that is down for good. VM callers that push best effort without ignoreErrors
      // (master failover) rely on the first failure, so they must not wait either.
      retryRpcFailures = !taskParams().ignoreErrors && Util.isKubernetesBasedUniverse(universe);

      if (!taskParams().updateMasterAddrs) {
        String ysqlPgConfCsv =
            getInMemoryYsqlPgConfCsv(
                universe,
                taskParams().nodeName,
                taskParams().serverType,
                gflags.getOrDefault(GFlagsUtil.YSQL_PG_CONF_CSV, ""),
                null /* vmTelemetryConfig */);
        if (ysqlPgConfCsv != null) {
          gflags.put(GFlagsUtil.YSQL_PG_CONF_CSV, ysqlPgConfCsv);
        }
      }
      if (universe.getUniverseDetails().getPrimaryCluster().userIntent.enableConnectionPooling
          && gflags.containsKey(GFlagsUtil.PSQL_PROXY_BIND_ADDRESS)) {
        String psqlProxyBindAddress = gflags.get(GFlagsUtil.PSQL_PROXY_BIND_ADDRESS);
        // Remove the port from the psql proxy bind address after the colon and add the internal PG
        // process port.
        String psqlProxyBindAddressWithoutPort =
            psqlProxyBindAddress.substring(0, psqlProxyBindAddress.lastIndexOf(":"));
        String ysqlConnMgrPort =
            String.valueOf(
                universe.getUniverseDetails().communicationPorts.internalYsqlServerRpcPort);
        gflags.put(
            GFlagsUtil.PSQL_PROXY_BIND_ADDRESS,
            psqlProxyBindAddressWithoutPort + ":" + ysqlConnMgrPort);
      }
      if (taskParams().gflagsToReset != null) {
        for (Entry<String, String> gflag : taskParams().gflagsToReset.entrySet()) {
          setFlag(client, gflag.getKey(), gflag.getValue(), hp);
        }
      }
      // allowed_preview_flags_csv should be set first in order to set the preview flags.
      if (gflags.containsKey(GFlagsUtil.ALLOWED_PREVIEW_FLAGS_CSV)) {
        log.info(
            "Setting Allowed Preview Flags for {} on node {}",
            taskParams().serverType,
            taskParams().nodeName);
        setFlag(
            client,
            GFlagsUtil.ALLOWED_PREVIEW_FLAGS_CSV,
            gflags.get(GFlagsUtil.ALLOWED_PREVIEW_FLAGS_CSV),
            hp);
        gflags.remove(GFlagsUtil.ALLOWED_PREVIEW_FLAGS_CSV);
        log.info(
            "Setting remaining flags for {} on node {}",
            taskParams().serverType,
            taskParams().nodeName);
      }
      for (Entry<String, String> gflag : gflags.entrySet()) {
        setFlag(client, gflag.getKey(), gflag.getValue(), hp);
      }
    } catch (Exception e) {
      log.error("{} hit error : {}", getName(), e.getMessage());
      throw new RuntimeException(e);
    }
  }

  /**
   * Returns the ysql_pg_conf_csv to set in memory, built like the server's config so GFlagsUpgrade
   * sees no change; null when there is nothing to set. vmTelemetryConfig overrides the saved one.
   */
  @Nullable
  public static String getInMemoryYsqlPgConfCsv(
      Universe universe,
      String nodeName,
      ServerType serverType,
      String userYsqlPgConfCsv,
      @Nullable TelemetryConfig vmTelemetryConfig) {
    // Same telemetry source as the server's config: VM only with YSQL on, K8s helm tservers only.
    TelemetryConfig telemetryConfig = null;
    boolean isKubernetes = Util.isKubernetesBasedUniverse(universe);
    if (!isKubernetes) {
      NodeDetails node = universe.getNode(nodeName);
      Cluster cluster = node == null ? null : universe.getCluster(node.placementUuid);
      if (cluster == null) {
        cluster = universe.getUniverseDetails().getPrimaryCluster();
      }
      if (cluster.userIntent.enableYSQL) {
        telemetryConfig =
            vmTelemetryConfig != null
                ? vmTelemetryConfig
                : OtelCollectorUtil.getCurrentTelemetryConfig(universe);
      }
    } else if (serverType == ServerType.TSERVER) {
      telemetryConfig = OtelCollectorUtil.getPersistedTelemetryConfig(universe.getUniverseUUID());
    }
    String telemetryYsqlPgConfCsv =
        telemetryConfig == null
            ? ""
            : GFlagsUtil.getYsqlPgConfCsv(
                telemetryConfig.getAuditLogConfig(), telemetryConfig.getQueryLogConfig());
    String baseYsqlPgConfCsv = StringUtils.defaultString(userYsqlPgConfCsv);
    if (GFlagsUtil.areNewInstallGFlagsApplied(universe)) {
      baseYsqlPgConfCsv =
          GFlagsUtil.mergeCSVs(
              baseYsqlPgConfCsv,
              universe
                  .getNewInstallGFlags(serverType)
                  .getOrDefault(GFlagsUtil.YSQL_PG_CONF_CSV, ""),
              true);
    }
    if (StringUtils.isBlank(baseYsqlPgConfCsv) && StringUtils.isBlank(telemetryYsqlPgConfCsv)) {
      return null;
    }
    // Like KubernetesCommandExecutor: helm keeps the raw value without an audit or query section.
    if (isKubernetes && (telemetryConfig == null || !telemetryConfig.requiresYsqlPgConfCsv())) {
      return baseYsqlPgConfCsv;
    }
    return GFlagsUtil.overrideWithTelemetryYsqlPgConfCsv(baseYsqlPgConfCsv, telemetryYsqlPgConfCsv);
  }

  // Package-private so tests can stub the timeout and the wait.
  Duration retryTimeout() {
    return config.getDuration("yb.wait_for_server_timeout");
  }

  void waitBeforeRetry(Duration delay) {
    waitFor(delay);
  }

  private void setFlag(YBClientApi client, String gflag, String value, HostAndPort hp)
      throws Exception {
    log.debug("Setting gflag {} on node {} via non-restart rpc", gflag, hp);
    boolean setSuccess;
    while (true) {
      try {
        setSuccess = client.setFlag(hp, gflag, value, taskParams().force);
        break;
      } catch (Exception e) {
        // A server that answers and refuses the flag is not retried. The deadline is checked only
        // between attempts, so an attempt that hangs can run one admin operation timeout past it.
        if (!retryRpcFailures
            || ExceptionUtils.indexOfType(e, InterruptedException.class) >= 0
            || System.currentTimeMillis() + RETRY_DELAY.toMillis() >= retryDeadlineMs) {
          throw e;
        }
        log.warn(
            "Retrying gflag {} on {} {} in {}: {}",
            gflag,
            taskParams().serverType,
            taskParams().nodeName,
            RETRY_DELAY,
            e.getMessage());
        waitBeforeRetry(RETRY_DELAY);
      }
    }
    if (!setSuccess) {
      throw new RuntimeException(
          "Could not set gflag "
              + gflag
              + " for "
              + taskParams().serverType
              + " on node "
              + taskParams().nodeName);
    }
  }
}
