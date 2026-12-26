/*
 * Copyright 2022 YugabyteDB, Inc. and Contributors
 *
 * Licensed under the Polyform Free Trial License 1.0.0 (the "License"); you
 * may not use this file except in compliance with the License. You
 * may obtain a copy of the License at
 *
 * http://github.com/YugaByte/yugabyte-db/blob/master/licenses/POLYFORM-FREE-TRIAL-LICENSE-1.0.0.txt
 */

package com.yugabyte.yw.common.config;

import com.google.common.collect.ImmutableList;
import com.yugabyte.yw.commissioner.tasks.UniverseTaskBase.VersionCheckMode;
import com.yugabyte.yw.common.CloudUtil.Protocol;
import com.yugabyte.yw.common.NodeManager.SkipCertValidationType;
import com.yugabyte.yw.common.config.ConfKeyInfo.ConfKeyTags;
import com.yugabyte.yw.forms.RuntimeConfigFormData.ScopedConfig.ScopeType;
import java.time.Duration;
import java.util.List;

public class UniverseConfKeys extends RuntimeConfigKeysModule {

  public static final ConfKeyInfo<Duration> alertMaxClockSkew =
      new ConfKeyInfo<>(
          "yb.alert.max_clock_skew_ms",
          ScopeType.UNIVERSE,
          "Clock Skew",
          "Default threshold for Clock Skew alert",
          ConfDataType.DurationType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Boolean> healthLogOutput =
      new ConfKeyInfo<>(
          "yb.health.logOutput",
          ScopeType.UNIVERSE,
          "Health Log Output",
          "It determines whether to log the output "
              + "of the node health check script to the console",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Integer> nodeCheckTimeoutSec =
      new ConfKeyInfo<>(
          "yb.health.nodeCheckTimeoutSec",
          ScopeType.UNIVERSE,
          "Node Checkout Time",
          "The timeout (in seconds) for node check operation as part of universe health check",
          ConfDataType.IntegerType,
          ImmutableList.of(ConfKeyTags.PUBLIC));

  public static final ConfKeyInfo<Integer> nodeCheckTimeoutDdlSec =
      new ConfKeyInfo<>(
          "yb.health.nodeCheckTimeoutDdlSec",
          ScopeType.UNIVERSE,
          "Node Checkout Time for DDL check",
          "The timeout (in seconds) for node check operation as part of universe health check in"
              + " case DDL atomicity check is performed",
          ConfDataType.IntegerType,
          ImmutableList.of(ConfKeyTags.PUBLIC));

  public static final ConfKeyInfo<Boolean> ddlAtomicityCheckEnabled =
      new ConfKeyInfo<>(
          "yb.health.ddl_atomicity_check_enabled",
          ScopeType.UNIVERSE,
          "DDL Atomicity Check Enabled",
          "If we want to perform DDL atomicity check for the universe periodically",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.PUBLIC));

  public static final ConfKeyInfo<Integer> ddlAtomicityIntervalSec =
      new ConfKeyInfo<>(
          "yb.health.ddl_atomicity_interval_sec",
          ScopeType.UNIVERSE,
          "DDL Atomicity Check Interval",
          "The interval (in seconds) between DDL atomicity checks",
          ConfDataType.IntegerType,
          ImmutableList.of(ConfKeyTags.PUBLIC));

  public static final ConfKeyInfo<Boolean> ybUpgradeBlacklistLeaders =
      new ConfKeyInfo<>(
          "yb.upgrade.blacklist_leaders",
          ScopeType.UNIVERSE,
          "YB Upgrade Blacklist Leaders",
          "Determines (boolean) whether we enable/disable "
              + "leader blacklisting when performing universe/node tasks",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Integer> ybUpgradeBlacklistLeaderWaitTimeMs =
      new ConfKeyInfo<>(
          "yb.upgrade.blacklist_leader_wait_time_ms",
          ScopeType.UNIVERSE,
          "YB Upgrade Blacklist Leader Wait Time in Ms",
          "The timeout (in milliseconds) that we wait of leader blacklisting on a node to complete",
          ConfDataType.IntegerType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Boolean> leaderBlacklistFailOnTimeout =
      new ConfKeyInfo<>(
          "yb.node_ops.leader_blacklist.fail_on_timeout",
          ScopeType.UNIVERSE,
          "Fail task on leader blacklist timeout",
          "Determines (boolean) whether we fail the task after waiting for leader blacklist "
              + "timeout is reached",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Duration> ybUpgradeBlacklistLeaderWaitAfterCompletion =
      new ConfKeyInfo<>(
          "yb.upgrade.blacklist_leader_wait_after_completion",
          ScopeType.UNIVERSE,
          "YB Upgrade Wait After Leader Blacklist Completion",
          "Additional time to wait after the leader-blacklist operation completes and before "
              + "stopping a tserver during rolling restarts/upgrades, giving resident tablet "
              + "leaders extra time to drain. Defaults to 0 (disabled).",
          ConfDataType.DurationType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Boolean> ybUpgradeStepDownMasterLeader =
      new ConfKeyInfo<>(
          "yb.upgrade.step_down_master_leader",
          ScopeType.UNIVERSE,
          "YB Upgrade Step Down Master Leader",
          "Step the master leader down before its pod is restarted during Kubernetes rolling "
              + "operations, so leadership moves before the pod goes away",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.INTERNAL));
  public static final ConfKeyInfo<Integer> ybUpgradeMaxFollowerLagThresholdMs =
      new ConfKeyInfo<>(
          "yb.upgrade.max_follower_lag_threshold_ms",
          ScopeType.UNIVERSE,
          "YB Upgrade Max Follower Lag Threshold ",
          "The maximum time (in milliseconds) that we allow a tserver to be behind its peers",
          ConfDataType.IntegerType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  // TODO(): Add correct metadata
  public static final ConfKeyInfo<Boolean> allowDowngrades =
      new ConfKeyInfo<>(
          "yb.upgrade.allow_downgrades",
          ScopeType.UNIVERSE,
          "YB Upgrade Allow Downgrades",
          "TODO - Leave this for feature owners to fill in",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.INTERNAL));
  public static final ConfKeyInfo<Boolean> singleConnectionYsqlUpgrade =
      new ConfKeyInfo<>(
          "yb.upgrade.single_connection_ysql_upgrade",
          ScopeType.UNIVERSE,
          "YB Upgrade Use Single Connection Param",
          "The flag, which controls, "
              + "if YSQL catalog upgrade will be performed in single or multi connection mode."
              + "Single connection mode makes it work even on tiny DB nodes.",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Duration> ybEditWaitDurationBeforeBlacklistClear =
      new ConfKeyInfo<>(
          "yb.edit.wait_before_blacklist_clear",
          ScopeType.UNIVERSE,
          "YB edit sleep time in ms before blacklist clear in ms",
          "Sleep time before clearing nodes from blacklist in ms",
          ConfDataType.DurationType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Boolean> ybEditWaitForLeadersOnPreferred =
      new ConfKeyInfo<>(
          "yb.edit.wait_for_leaders_on_preferred",
          ScopeType.UNIVERSE,
          "YB Edit Wait For Leaders On Preferred Only",
          "Controls whether we perform the createWaitForLeadersOnPreferredOnly subtask"
              + "in editUniverse",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.INTERNAL));
  public static final ConfKeyInfo<Integer> ybNumReleasesToKeepDefault =
      new ConfKeyInfo<>(
          "yb.releases.num_releases_to_keep_default",
          ScopeType.UNIVERSE,
          "Default Releases Count",
          "Number of Releases to Keep",
          ConfDataType.IntegerType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Integer> ybNumReleasesToKeepCloud =
      new ConfKeyInfo<>(
          "yb.releases.num_releases_to_keep_cloud",
          ScopeType.UNIVERSE,
          "Cloud Releases Count",
          "Number Of Cloud Releases To Keep",
          ConfDataType.IntegerType,
          ImmutableList.of(ConfKeyTags.PUBLIC));

  @Deprecated
  public static final ConfKeyInfo<Integer> dbMemPostgresMaxMemMb =
      new ConfKeyInfo<>(
          "yb.dbmem.postgres.max_mem_mb",
          ScopeType.UNIVERSE,
          "DB Postgres Max Mem (DEPRECATED)",
          "Amount of memory to limit the postgres process to via the ysql cgroup. "
              + "DEPRECATED for now - use 'cgroupSize' in userIntent",
          ConfDataType.IntegerType,
          ImmutableList.of(ConfKeyTags.INTERNAL));

  @Deprecated
  public static final ConfKeyInfo<Integer> dbMemPostgresReadReplicaMaxMemMb =
      new ConfKeyInfo<>(
          "yb.dbmem.postgres.rr_max_mem_mb",
          ScopeType.UNIVERSE,
          "DB Postgres Max Mem for read replicas (DEPRECATED)",
          "The amount of memory in MB to limit the postgres process in read replicas to via the "
              + "ysql cgroup. "
              + "If the value is -1, it will default to the 'yb.dbmem.postgres.max_mem_mb' value. "
              + "0 will not set any cgroup limits. "
              + ">0 set max memory of postgres to this value for read replicas."
              + "DEPRECATED for now - use 'cgroupSize' in userIntent",
          ConfDataType.IntegerType,
          ImmutableList.of(ConfKeyTags.INTERNAL));

  public static final ConfKeyInfo<Long> dbMemAvailableLimit =
      new ConfKeyInfo<>(
          "yb.dbmem.checks.mem_available_limit_kb",
          ScopeType.UNIVERSE,
          "DB Available Mem Limit",
          "Minimum available memory required on DB nodes for software upgrade.",
          ConfDataType.LongType,
          ImmutableList.of(ConfKeyTags.PUBLIC));

  public static final ConfKeyInfo<Boolean> pgBasedBackup =
      new ConfKeyInfo<>(
          "yb.backup.pg_based",
          ScopeType.UNIVERSE,
          "PG Based Backup",
          "Enable PG-based backup",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Boolean> dbReadWriteTest =
      new ConfKeyInfo<>(
          "yb.metrics.db_read_write_test",
          ScopeType.UNIVERSE,
          "DB Read Write Test",
          "The flag defines, if we perform DB write-read check on DB nodes or not.",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Boolean> ysqlshConnectivityTest =
      new ConfKeyInfo<>(
          "yb.metrics.ysqlsh_connectivity_test",
          ScopeType.UNIVERSE,
          "YSQLSH Connectivity Test",
          "The flag defines, if we perform YSQLSH Connectivity check on DB nodes or not.",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Boolean> cqlshConnectivityTest =
      new ConfKeyInfo<>(
          "yb.metrics.cqlsh_connectivity_test",
          ScopeType.UNIVERSE,
          "CQLSH Connectivity Test",
          "The flag defines, if we perform CQLSH Connectivity check on DB nodes or not.",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<String> metricsCollectionLevel =
      new ConfKeyInfo<>(
          "yb.metrics.collection_level",
          ScopeType.UNIVERSE,
          "Metrics Collection Level",
          "DB node metrics collection level."
              + "ALL - collect all metrics, "
              + "NORMAL - default value, which only limits some per-table metrics, "
              + "TABLE_OFF - Disable table level metrics collection, "
              + "MINIMAL - limits both node level and further limits table level"
              + "metrics we collect and "
              + "OFF to completely disable metric collection.",
          ConfDataType.StringType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<VersionCheckMode> universeVersionCheckMode =
      new ConfKeyInfo<>(
          "yb.universe_version_check_mode",
          ScopeType.UNIVERSE,
          "Universe Version Check Mode",
          "Possible values: NEVER, HA_ONLY, ALWAYS",
          ConfDataType.VersionCheckModeEnum,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Boolean> taskOverrideForceUniverseLock =
      new ConfKeyInfo<>(
          "yb.task.override_force_universe_lock",
          ScopeType.UNIVERSE,
          "Override Force Universe Lock",
          "Whether overriding universe lock is allowed when force option is selected."
              + "If it is disabled, force option will wait for the lock to be released.",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  // TODO(): Add correct metadata
  public static final ConfKeyInfo<Boolean> enableSshKeyExpiration =
      new ConfKeyInfo<>(
          "yb.security.ssh_keys.enable_ssh_key_expiration",
          ScopeType.UNIVERSE,
          "Enable SSH Key Expiration",
          "TODO",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  // TODO(): Add correct metadata
  public static final ConfKeyInfo<Integer> sshKeyExpirationThresholdDays =
      new ConfKeyInfo<>(
          "yb.security.ssh_keys.ssh_key_expiration_threshold_days",
          ScopeType.UNIVERSE,
          "SSh Key Expiration Threshold",
          "TODO",
          ConfDataType.IntegerType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Boolean> enableSSE =
      new ConfKeyInfo<>(
          "yb.backup.enable_sse",
          ScopeType.UNIVERSE,
          "Enable SSE",
          "Enable SSE during backup/restore",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Boolean> allowTableByTableBackupYCQL =
      new ConfKeyInfo<>(
          "yb.backup.allow_table_by_table_backup_ycql",
          ScopeType.UNIVERSE,
          "Allow Table by Table backups for YCQL",
          "Backup tables individually during YCQL backup",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<String> nfsDirs =
      new ConfKeyInfo<>(
          "yb.ybc_flags.nfs_dirs",
          ScopeType.UNIVERSE,
          "NFS Directry Path",
          "Authorised NFS directories for backups",
          ConfDataType.StringType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Integer> maxThreads =
      new ConfKeyInfo<>(
          "yb.perf_advisor.max_threads",
          ScopeType.UNIVERSE,
          "Max Thread Count",
          "Max number of threads to support parallel querying of nodes",
          ConfDataType.IntegerType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Boolean> ybcAllowScheduledUpgrade =
      new ConfKeyInfo<>(
          "ybc.upgrade.allow_scheduled_upgrade",
          ScopeType.UNIVERSE,
          "Allow Scheduled YBC Upgrades",
          "Enable Scheduled upgrade of ybc on the universe",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Boolean> gflagsAllowUserOverride =
      new ConfKeyInfo<>(
          "yb.gflags.allow_user_override",
          ScopeType.UNIVERSE,
          "Allow User Gflags Override",
          "Allow users to override default Gflags values",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Boolean> skipPrechecksForNonRollingGFlagsUpgrade =
      new ConfKeyInfo<>(
          "yb.gflags.skip_prechecks_for_non_rolling_upgrade",
          ScopeType.UNIVERSE,
          "Skip Prechecks for Non-Rolling GFlags Upgrade",
          "Skip cluster consistency, node data directory disk space, consistency table, and "
              + "ValidateGFlags checks during a non-rolling gflags upgrade",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Boolean> enableTriggerAPI =
      new ConfKeyInfo<>(
          "yb.health.trigger_api.enabled",
          ScopeType.UNIVERSE,
          "Enable Trigger API",
          "Allow trigger_health_check API to be called",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Boolean> backupLogVerbose =
      new ConfKeyInfo<>(
          "yb.backup.log.verbose",
          ScopeType.UNIVERSE,
          "Verbose Backup Log",
          "Enable verbose backup logging",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Boolean> waitForLbForAddedNodes =
      new ConfKeyInfo<>(
          "yb.wait_for_lb_for_added_nodes",
          ScopeType.UNIVERSE,
          "Wait for LB for Added Nodes",
          "Wait for Load Balancer for added nodes",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Duration> waitForMasterLeaderTimeout =
      new ConfKeyInfo<>(
          "yb.wait_for_master_leader_timeout",
          ScopeType.UNIVERSE,
          "Wait For master Leader timeout",
          "Time in seconds to wait for master leader before timeout for List tables API",
          ConfDataType.DurationType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Integer> slowQueryLimit =
      new ConfKeyInfo<>(
          "yb.query_stats.slow_queries.limit",
          ScopeType.UNIVERSE,
          "Slow Queries Limit",
          "The number of queries to fetch.",
          ConfDataType.IntegerType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<String> slowQueryOrderByKey =
      new ConfKeyInfo<>(
          "yb.query_stats.slow_queries.order_by",
          ScopeType.UNIVERSE,
          "Slow Queries Order By Key",
          "We sort queries by this metric. Possible values: total_time, max_time, mean_time, rows,"
              + " calls",
          ConfDataType.StringType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Boolean> setEnableNestloopOff =
      new ConfKeyInfo<>(
          "yb.query_stats.slow_queries.set_enable_nestloop_off",
          ScopeType.UNIVERSE,
          "Turn off batch nest loop for running slow sql queries",
          "This config turns off and on batch nestloop during running the join statement "
              + "for slow queries. If true, it will be turned off and we expect better "
              + "performance.",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<List> excludedQueries =
      new ConfKeyInfo<>(
          "yb.query_stats.excluded_queries",
          ScopeType.UNIVERSE,
          "Excluded Queries",
          "List of queries to exclude from slow queries.",
          ConfDataType.StringListType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Integer> slowQueryLength =
      new ConfKeyInfo<>(
          "yb.query_stats.slow_queries.query_length",
          ScopeType.UNIVERSE,
          "Query character limit",
          "Query character limit in slow queries.",
          ConfDataType.IntegerType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Integer> slowQueryRetentionDays =
      new ConfKeyInfo<>(
          "yb.query_stats.slow_queries.retention_period_days",
          ScopeType.UNIVERSE,
          "Slow queries retention period",
          "Data retention period (in days) if slow query aggregation is enabled.",
          ConfDataType.IntegerType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Boolean> slowQueryDisableAggregation =
      new ConfKeyInfo<>(
          "yb.query_stats.slow_queries.disable_aggregation",
          ScopeType.UNIVERSE,
          "Disable Slow queries aggregation",
          "If enabled, slow queries data will be stored for universe, once per hour.",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Boolean> slowQueryDisableCommandLogging =
      new ConfKeyInfo<>(
          "yb.query_stats.slow_queries.disable_command_logging",
          ScopeType.UNIVERSE,
          "Disable Slow queries logs in yugabyte anywhere logging",
          "Disable Slow queries command logging in the Yugabyte Anywhere Logs",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.INTERNAL));
  public static final ConfKeyInfo<Boolean> paActiveTableMetricsEnabled =
      new ConfKeyInfo<>(
          "yb.pa.active_table_metrics.enabled",
          ScopeType.UNIVERSE,
          "Perf Advisor Collector active table metrics",
          "Have Perf Advisor Collector push the universe's most active and largest tables to its"
              + " TServers, so Prometheus scrapes that opt into filtering keep table-level metrics"
              + " only for those tables",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.INTERNAL));
  public static final ConfKeyInfo<Boolean> perfAdvisorEnabled =
      new ConfKeyInfo<>(
          "yb.perf_advisor.enabled",
          ScopeType.UNIVERSE,
          "Enable Performance Advisor",
          "Defines if performance advisor is enabled for the universe or not",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Integer> perfAdvisorUniverseFrequencyMins =
      new ConfKeyInfo<>(
          "yb.perf_advisor.universe_frequency_mins",
          ScopeType.UNIVERSE,
          "Performance Advisor Run Frequency",
          "Defines performance advisor run frequency for universe",
          ConfDataType.IntegerType,
          ImmutableList.of(ConfKeyTags.PUBLIC));

  public static final ConfKeyInfo<Double> perfAdvisorConnectionSkewThreshold =
      new ConfKeyInfo<>(
          "yb.perf_advisor.connection_skew_threshold_pct",
          ScopeType.UNIVERSE,
          "Performance Advisor connection skew threshold",
          "Defines max difference between avg connections count usage and"
              + " node connection count before connection skew recommendation is raised",
          ConfDataType.DoubleType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Integer> perfAdvisorConnectionSkewMinConnections =
      new ConfKeyInfo<>(
          "yb.perf_advisor.connection_skew_min_connections",
          ScopeType.UNIVERSE,
          "Performance Advisor connection skew min connections",
          "Defines minimal number of connections for connection "
              + "skew recommendation to be raised",
          ConfDataType.IntegerType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Integer> perfAdvisorConnectionSkewIntervalMins =
      new ConfKeyInfo<>(
          "yb.perf_advisor.connection_skew_interval_mins",
          ScopeType.UNIVERSE,
          "Performance Advisor connection skew interval mins",
          "Defines time interval for connection skew recommendation check, in minutes",
          ConfDataType.IntegerType,
          ImmutableList.of(ConfKeyTags.PUBLIC));

  public static final ConfKeyInfo<Double> perfAdvisorCpuSkewThreshold =
      new ConfKeyInfo<>(
          "yb.perf_advisor.cpu_skew_threshold_pct",
          ScopeType.UNIVERSE,
          "Performance Advisor cpu skew threshold",
          "Defines max difference between avg cpu usage and"
              + " node cpu usage before cpu skew recommendation is raised",
          ConfDataType.DoubleType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Double> perfAdvisorCpuSkewMinUsage =
      new ConfKeyInfo<>(
          "yb.perf_advisor.cpu_skew_min_usage_pct",
          ScopeType.UNIVERSE,
          "Performance Advisor cpu skew min usage",
          "Defines minimal cpu usage for cpu skew recommendation to be raised",
          ConfDataType.DoubleType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Integer> perfAdvisorCpuSkewIntervalMins =
      new ConfKeyInfo<>(
          "yb.perf_advisor.cpu_skew_interval_mins",
          ScopeType.UNIVERSE,
          "Performance Advisor cpu skew interval mins",
          "Defines time interval for cpu skew recommendation check, in minutes",
          ConfDataType.IntegerType,
          ImmutableList.of(ConfKeyTags.PUBLIC));

  public static final ConfKeyInfo<Double> perfAdvisorCpuUsageThreshold =
      new ConfKeyInfo<>(
          "yb.perf_advisor.cpu_usage_threshold",
          ScopeType.UNIVERSE,
          "Performance Advisor CPU usage threshold",
          "Defines max allowed average CPU usage per 10 minutes before "
              + "CPU usage recommendation is raised",
          ConfDataType.DoubleType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Integer> perfAdvisorCpuUsageIntervalMins =
      new ConfKeyInfo<>(
          "yb.perf_advisor.cpu_usage_interval_mins",
          ScopeType.UNIVERSE,
          "Performance Advisor cpu usage interval mins",
          "Defines time interval for cpu usage recommendation check, in minutes",
          ConfDataType.IntegerType,
          ImmutableList.of(ConfKeyTags.PUBLIC));

  public static final ConfKeyInfo<Double> perfAdvisorQuerySkewThreshold =
      new ConfKeyInfo<>(
          "yb.perf_advisor.query_skew_threshold_pct",
          ScopeType.UNIVERSE,
          "Performance Advisor query skew threshold",
          "Defines max difference between avg queries count and"
              + " node queries count before query skew recommendation is raised",
          ConfDataType.DoubleType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Integer> perfAdvisorQuerySkewMinQueries =
      new ConfKeyInfo<>(
          "yb.perf_advisor.query_skew_min_queries",
          ScopeType.UNIVERSE,
          "Performance Advisor query skew min queries",
          "Defines minimal queries count for query skew recommendation to be raised",
          ConfDataType.IntegerType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Integer> perfAdvisorQuerySkewIntervalMins =
      new ConfKeyInfo<>(
          "yb.perf_advisor.query_skew_interval_mins",
          ScopeType.UNIVERSE,
          "Performance Advisor query skew interval mins",
          "Defines time interval for query skew recommendation check, in minutes",
          ConfDataType.IntegerType,
          ImmutableList.of(ConfKeyTags.PUBLIC));

  public static final ConfKeyInfo<Integer> perfAdvisorRejectedConnThreshold =
      new ConfKeyInfo<>(
          "yb.perf_advisor.rejected_conn_threshold",
          ScopeType.UNIVERSE,
          "Performance Advisor rejected connections threshold",
          "Defines number of rejected connections during configured interval"
              + " for rejected connections recommendation to be raised ",
          ConfDataType.IntegerType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Integer> perfAdvisorRejectedConnIntervalMins =
      new ConfKeyInfo<>(
          "yb.perf_advisor.rejected_conn_interval_mins",
          ScopeType.UNIVERSE,
          "Performance Advisor rejected connections interval mins",
          "Defines time interval for rejected connections recommendation check, in minutes",
          ConfDataType.IntegerType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Double> perfAdvisorHotShardWriteSkewThresholdPct =
      new ConfKeyInfo<>(
          "yb.perf_advisor.hot_shard_write_skew_threshold_pct",
          ScopeType.UNIVERSE,
          "Performance Advisor hot shard write skew threshold",
          "Defines max difference between average node writes and hot shard node writes before "
              + "hot shard recommendation is raised",
          ConfDataType.DoubleType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Double> perfAdvisorHotShardReadSkewThresholdPct =
      new ConfKeyInfo<>(
          "yb.perf_advisor.hot_shard_read_skew_threshold_pct",
          ScopeType.UNIVERSE,
          "Performance Advisor hot shard read skew threshold",
          "Defines max difference between average node reads and hot shard node reads before "
              + "hot shard recommendation is raised",
          ConfDataType.DoubleType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Integer> perfAdvisorHotShardIntervalMins =
      new ConfKeyInfo<>(
          "yb.perf_advisor.hot_shard_interval_mins",
          ScopeType.UNIVERSE,
          "Performance Advisor hot shard interval mins",
          "Defines time interval for hot hard recommendation check, in minutes",
          ConfDataType.IntegerType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Integer> perfAdvisorHotShardMinimalWrites =
      new ConfKeyInfo<>(
          "yb.perf_advisor.hot_shard_min_node_writes",
          ScopeType.UNIVERSE,
          "Performance Advisor hot shard minimal writes",
          "Defines min writes for hot shard recommendation to be raised",
          ConfDataType.IntegerType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Integer> perfAdvisorHotShardMinimalReads =
      new ConfKeyInfo<>(
          "yb.perf_advisor.hot_shard_min_node_reads",
          ScopeType.UNIVERSE,
          "Performance Advisor hot shard minimal reads",
          "Defines min reads for hot shard recommendation to be raised",
          ConfDataType.IntegerType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<SkipCertValidationType> tlsSkipCertValidation =
      new ConfKeyInfo<>(
          "yb.tls.skip_cert_validation",
          ScopeType.UNIVERSE,
          "Skip TLS Cert Validation",
          "Used to skip certificates validation for the configure phase."
              + "Possible values - ALL, HOSTNAME, REQUIRE_SAN, NONE",
          ConfDataType.SkipCertValdationEnum,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Boolean> deleteOrphanSnapshotOnStartup =
      new ConfKeyInfo<>(
          "yb.snapshot_cleanup.delete_orphan_on_startup",
          ScopeType.UNIVERSE,
          "Clean Orphan snapshots",
          "Clean orphan(non-scheduled) snapshots on Yugaware startup/restart",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Boolean> nodeUIHttpsEnabled =
      new ConfKeyInfo<>(
          "yb.node_ui.https.enabled",
          ScopeType.UNIVERSE,
          "Enable https on Master/TServer UI",
          "Allow https on Master/TServer UI for a universe",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Boolean> nodeExporterTlsEnabled =
      new ConfKeyInfo<>(
          "yb.node_exporter.tls.enabled",
          ScopeType.UNIVERSE,
          "Enable TLS on Node Exporter",
          "Serve node_exporter over HTTPS on universes with node-to-node encryption: on VMs once"
              + " every node runs the user-level node_exporter unit, on Kubernetes through the"
              + " node_exporter sidecar.",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.INTERNAL));
  public static final ConfKeyInfo<Long> helmTimeoutSecs =
      new ConfKeyInfo<>(
          "yb.helm.timeout_secs",
          ScopeType.UNIVERSE,
          "Helm Timeout in Seconds",
          "Timeout used for internal universe-level helm operations like install/upgrade in secs",
          ConfDataType.LongType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Boolean> enablePerfAdvisor =
      new ConfKeyInfo<>(
          "yb.ui.feature_flags.perf_advisor",
          ScopeType.UNIVERSE,
          "Enable Perf Advisor to view recommendations",
          "Builds recommendations to help tune our applications accordingly",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Boolean> promoteAutoFlag =
      new ConfKeyInfo<>(
          "yb.upgrade.promote_auto_flag",
          ScopeType.UNIVERSE,
          "Promote AutoFlags",
          "Promotes Auto flags while upgrading YB-DB",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  // FIXME: The milliSeconds suffix does not make sense since the type is Duration.
  public static final ConfKeyInfo<Duration> autoFlagUpdateSleepTimeInMilliSeconds =
      new ConfKeyInfo<>(
          "yb.upgrade.auto_flag_update_sleep_time_ms",
          ScopeType.UNIVERSE,
          "Sleep time after auto flags are updated.",
          "Controls the amount of time(ms) to wait after auto flags are updated",
          ConfDataType.DurationType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Boolean> allowUpgradeOnTransitUniverse =
      new ConfKeyInfo<>(
          "yb.upgrade.allow_upgrade_on_transit_universe",
          ScopeType.UNIVERSE,
          "Allow upgrade on transit universe",
          "Allow universe upgrade when nodes are in transit mode",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Boolean> promoteAutoFlagsForceFully =
      new ConfKeyInfo<>(
          "yb.upgrade.promote_flags_forcefully",
          ScopeType.UNIVERSE,
          "Promote AutoFlags Forcefully",
          "Promote AutoFlags Forcefully during software upgrade",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Long> minIncrementalScheduleFrequencyInSecs =
      new ConfKeyInfo<>(
          "yb.backup.minIncrementalScheduleFrequencyInSecs",
          ScopeType.UNIVERSE,
          "Minimum Incremental backup schedule frequency",
          "Minimum Incremental backup schedule frequency in seconds",
          ConfDataType.LongType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<String> universeLogsRegexPattern =
      new ConfKeyInfo<>(
          "yb.support_bundle.universe_logs_regex_pattern",
          ScopeType.UNIVERSE,
          "Universe logs regex pattern",
          "Universe logs regex pattern in support bundle",
          ConfDataType.StringType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<String> postgresLogsRegexPattern =
      new ConfKeyInfo<>(
          "yb.support_bundle.postgres_logs_regex_pattern",
          ScopeType.UNIVERSE,
          "Postgres logs regex pattern",
          "Postgres logs regex pattern in support bundle",
          ConfDataType.StringType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<String> connectionPoolingLogsRegexPattern =
      new ConfKeyInfo<>(
          "yb.support_bundle.connection_pooling_logs_regex_pattern",
          ScopeType.UNIVERSE,
          "Connection Pooling logs regex pattern",
          "Connection Pooling logs regex pattern in support bundle",
          ConfDataType.StringType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<String> systemLogsRegexPattern =
      new ConfKeyInfo<>(
          "yb.support_bundle.system_logs_regex_pattern",
          ScopeType.UNIVERSE,
          "System logs regex pattern",
          "System logs under /var/log to collect in the support bundle, with their rotations."
              + " Defaults to messages (RHEL-family) and syslog (Debian/Ubuntu). Group 1 must"
              + " capture the base log name.",
          ConfDataType.StringType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Boolean> collectJournaldLogs =
      new ConfKeyInfo<>(
          "yb.support_bundle.collect_journald_logs",
          ScopeType.UNIVERSE,
          "Collect journald logs",
          "Collect the systemd journal for the requested time window in the support bundle, in"
              + " addition to (never instead of) the /var/log system log files.",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Integer> ysqlUpgradeTimeoutSec =
      new ConfKeyInfo<>(
          "yb.upgrade.ysql_upgrade_timeout_sec",
          ScopeType.UNIVERSE,
          "YSQL Upgrade Timeout in seconds",
          "Controls the yb-client admin operation timeout when performing the runUpgradeYSQL "
              + "subtask rpc calls.",
          ConfDataType.IntegerType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Duration> nodeCloudDetectionTimeout =
      new ConfKeyInfo<>(
          "yb.checks.node_cloud_detection.timeout",
          ScopeType.UNIVERSE,
          "Node cloud detection timeout",
          "Bounds the instance-metadata probe that detects which cloud an on-prem node physically"
              + " runs on. Each endpoint inside the probe is given 2 seconds, so lowering this"
              + " below the total can cut the probe short and leave the node's cloud unknown.",
          ConfDataType.DurationType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Duration> underReplicatedTabletsTimeout =
      new ConfKeyInfo<>(
          "yb.checks.under_replicated_tablets.timeout",
          ScopeType.UNIVERSE,
          "Under replicated tablets check timeout",
          "Controls the max time out when performing the checkUnderReplicatedTablets subtask",
          ConfDataType.DurationType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Boolean> underReplicatedTabletsCheckEnabled =
      new ConfKeyInfo<>(
          "yb.checks.under_replicated_tablets.enabled",
          ScopeType.UNIVERSE,
          "Enabling under replicated tablets check",
          "Controls whether or not to perform the checkUnderReplicatedTablets subtask",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Duration> changeMasterConfigCheckTimeout =
      new ConfKeyInfo<>(
          "yb.checks.change_master_config.timeout",
          ScopeType.UNIVERSE,
          "Master config change result check timeout",
          "Controls the max time out when waiting for master config change to finish",
          ConfDataType.DurationType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Boolean> changeMasterConfigCheckEnabled =
      new ConfKeyInfo<>(
          "yb.checks.change_master_config.enabled",
          ScopeType.UNIVERSE,
          "Enabling Master config change result check",
          "Controls whether or not to wait for master config change to finish",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Boolean> followerLagCheckEnabled =
      new ConfKeyInfo<>(
          "yb.checks.follower_lag.enabled",
          ScopeType.UNIVERSE,
          "Enabling follower lag check",
          "Controls whether or not to perform the follower lag checks",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Duration> followerLagTimeout =
      new ConfKeyInfo<>(
          "yb.checks.follower_lag.timeout",
          ScopeType.UNIVERSE,
          "Follower lag check timeout",
          "Controls the max time out when performing follower lag checks",
          ConfDataType.DurationType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Duration> followerLagMaxThreshold =
      new ConfKeyInfo<>(
          "yb.checks.follower_lag.max_threshold",
          ScopeType.UNIVERSE,
          "Max threshold for follower lag",
          "The maximum time that we allow a tserver to be behind its peers",
          ConfDataType.DurationType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Duration> waitForServerReadyTimeout =
      new ConfKeyInfo<>(
          "yb.checks.wait_for_server_ready.timeout",
          ScopeType.UNIVERSE,
          "Wait for server ready timeout",
          "Controls the max time for server to finish locally bootstrapping",
          ConfDataType.DurationType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Duration> waitForServerReadyStallTimeout =
      new ConfKeyInfo<>(
          "yb.checks.wait_for_server_ready.stall_timeout",
          ScopeType.UNIVERSE,
          "Wait for server ready stall timeout",
          "Fail waiting for the server to be ready if neither the number of running tablets has"
              + " reached a new high nor the number of tablets not running a new low for this"
              + " long. Zero disables the check, leaving only the timeout.",
          ConfDataType.DurationType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Long> checkMemoryTimeoutSecs =
      new ConfKeyInfo<>(
          "yb.dbmem.checks.timeout",
          ScopeType.UNIVERSE,
          "Memory check timeout",
          "Timeout for memory check in secs",
          ConfDataType.LongType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Long> checkCpuCgroupTimeoutSecs =
      new ConfKeyInfo<>(
          "yb.checks.cpu_cgroup.timeout",
          ScopeType.UNIVERSE,
          "CPU cgroup precheck timeout",
          "Timeout (in seconds) for the CPU cgroup precheck script executed on each on-prem node",
          ConfDataType.LongType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Duration> sleepTimeBeforeRestoreXClusterSetup =
      new ConfKeyInfo<>(
          "yb.xcluster.sleep_time_before_restore",
          ScopeType.UNIVERSE,
          "Wait time before doing restore during xCluster setup task",
          "The amount of time to sleep (wait) before executing restore subtask during "
              + "xCluster setup; it is useful because xCluster setup also drops the database "
              + "before restore and the sleep makes sure the drop operation has reached all "
              + "the nodes",
          ConfDataType.DurationType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Boolean> useServerBroadcastAddressForYbBackup =
      new ConfKeyInfo<>(
          "yb.backup.use_server_broadcast_address_for_yb_backup",
          ScopeType.UNIVERSE,
          "Use server broadcast address for yb_backup",
          "Controls whether server_broadcast_address entry should be used during yb_backup.py"
              + " backup/restore",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Long> slowQueryTimeoutSecs =
      new ConfKeyInfo<>(
          "yb.query_stats.slow_queries.timeout_secs",
          ScopeType.UNIVERSE,
          "Slow Queries Timeout",
          "Timeout in secs for slow queries",
          ConfDataType.LongType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Long> ysqlTimeoutSecs =
      new ConfKeyInfo<>(
          "yb.ysql_timeout_secs",
          ScopeType.UNIVERSE,
          "YSQL Queries Timeout",
          "Timeout in secs for YSQL queries",
          ConfDataType.LongType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Long> ysqlConsistencyTimeoutSecs =
      new ConfKeyInfo<>(
          "yb.universe.consistency_check.ysql_timeout_secs",
          ScopeType.UNIVERSE,
          "YSQL Queries Timeout for Consistency Check Operations",
          "Timeout in secs for YSQL queries",
          ConfDataType.LongType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Integer> numCoresToKeep =
      new ConfKeyInfo<>(
          "yb.num_cores_to_keep",
          ScopeType.UNIVERSE,
          "Number of cores to keep",
          "Controls the configuration to set the number of cores to keep in the Ansible layer",
          ConfDataType.IntegerType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Boolean> ensureSyncGetReplicationStatus =
      new ConfKeyInfo<>(
          "yb.xcluster.ensure_sync_get_replication_status",
          ScopeType.UNIVERSE,
          "Whether to check YBA xCluster object is in sync with DB replication group",
          "It ensures that the YBA XCluster object for tables that are in replication is "
              + "in sync with replication group in DB. If they are not in sync and this is true, "
              + "getting the xCluster object will throw an exception and the user has to resync "
              + "the xCluster config.",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Boolean> skipXClusterSnapshotSchedules =
      new ConfKeyInfo<>(
          "yb.xcluster.db_scoped.skip_snapshot_schedules",
          ScopeType.UNIVERSE,
          "Skip PITR snapshot schedules for DB-scoped xCluster configs",
          "When enabled, YBA skips creating PITR snapshot schedules during DB-scoped xCluster/DR"
              + " setup. DR failover then uses the DB-side XClusterFailover RPC which creates"
              + " on-demand snapshots at failover time instead of relying on continuous PITR"
              + " snapshot schedules.",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<List> customHealthCheckPorts =
      new ConfKeyInfo<>(
          "yb.universe.network_load_balancer.custom_health_check_ports",
          ScopeType.UNIVERSE,
          "Network Load balancer health check ports",
          "Ports to use for health checks performed by the network load balancer. Invalid and "
              + "duplicate ports will be ignored. For GCP, only the first health "
              + "check port would be used.",
          ConfDataType.IntegerListType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Protocol> customHealthCheckProtocol =
      new ConfKeyInfo<>(
          "yb.universe.network_load_balancer.custom_health_check_protocol",
          ScopeType.UNIVERSE,
          "Network Load balancer health check protocol",
          "Protocol to use for health checks performed by the network load balancer",
          ConfDataType.ProtocolEnum,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<List> customHealthCheckPaths =
      new ConfKeyInfo<>(
          "yb.universe.network_load_balancer.custom_health_check_paths",
          ScopeType.UNIVERSE,
          "Network Load balancer health check paths",
          "Paths probed by HTTP/HTTPS health checks performed by the network load balancer. "
              + "Paths are mapped one-to-one with the custom health check ports "
              + "runtime configuration.",
          ConfDataType.StringListType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Boolean> validateLocalRelease =
      new ConfKeyInfo<>(
          "yb.universe.validate_local_release",
          ScopeType.UNIVERSE,
          "Validate filepath for local release",
          "For certain tasks validates the existence of local filepath for the universe software "
              + "version.",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Boolean> enableRollbackSupport =
      new ConfKeyInfo<>(
          "yb.upgrade.enable_rollback_support",
          ScopeType.UNIVERSE,
          "Enable Rollback Support",
          "Enable Yugabyte DB Rollback support",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.INTERNAL));
  public static final ConfKeyInfo<Boolean> allowGFlagsOverrideDuringPreFinalize =
      new ConfKeyInfo<>(
          "yb.gflags.allow_during_prefinalize",
          ScopeType.UNIVERSE,
          "Allow editing GFlags for a universe in pre-finalize state",
          "Allow editing GFlags for a universe in pre-finalize state",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.INTERNAL));
  public static final ConfKeyInfo<Duration> pitrCreatePollDelay =
      new ConfKeyInfo<>(
          "yb.pitr.create_poll_delay",
          ScopeType.UNIVERSE,
          "The delay before the next poll of the PITR config creation status",
          "It is the delay after which the create PITR config subtask rechecks the status of the"
              + " PITR config creation in each iteration",
          ConfDataType.DurationType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Duration> pitrRestorePollDelay =
      new ConfKeyInfo<>(
          "yb.pitr.restore_poll_delay",
          ScopeType.UNIVERSE,
          "The delay before the next poll of the PITR config restore status",
          "It is the delay after which the restore PITR config subtask rechecks the status of the"
              + " restore operation",
          ConfDataType.DurationType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Duration> pitrRestoreTimeout =
      new ConfKeyInfo<>(
          "yb.pitr.restore_timeout",
          ScopeType.UNIVERSE,
          "The timeout for restoring a universe using a PITR config",
          "It is the maximum time that the restore PITR config subtask waits for the restore"
              + " operation using PITR to be completed; otherwise, it will fail the operation",
          ConfDataType.DurationType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Duration> restoreSnapshotScheduleTimeout =
      new ConfKeyInfo<>(
          "yb.client.restore_snapshot_schedule_timeout",
          ScopeType.UNIVERSE,
          "YB client timeout for restoring a snapshot schedule",
          "The admin operation and socket read timeout used by the YB client when restoring a"
              + " snapshot schedule",
          ConfDataType.DurationType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Duration> pitrCreateTimeout =
      new ConfKeyInfo<>(
          "yb.pitr.create_timeout",
          ScopeType.UNIVERSE,
          "The timeout for creating a PITR config",
          "It is the maximum time that the create PITR config subtask waits for the PITR config "
              + "to be created; otherwise, it will fail the operation",
          ConfDataType.DurationType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Duration> pitrClonePollDelay =
      new ConfKeyInfo<>(
          "yb.pitr.clone_poll_delay",
          ScopeType.UNIVERSE,
          "The delay before the next poll of the clone namespace creation status",
          "It is the delay after which the clone namespace subtask rechecks the status of the"
              + " clone namespace creation in each iteration",
          ConfDataType.DurationType,
          ImmutableList.of(ConfKeyTags.INTERNAL));
  public static final ConfKeyInfo<Duration> pitrCloneTimeout =
      new ConfKeyInfo<>(
          "yb.pitr.clone_timeout",
          ScopeType.UNIVERSE,
          "The timeout for cloning a namespace",
          "It is the maximum time that the clone namespace subtask waits for the clone "
              + "to be created; otherwise, it will fail the operation",
          ConfDataType.DurationType,
          ImmutableList.of(ConfKeyTags.INTERNAL));
  public static final ConfKeyInfo<Boolean> xClusterNetworkConnectivityCheckEnabled =
      new ConfKeyInfo<>(
          "yb.xcluster.network_connectivity_check.enabled",
          ScopeType.UNIVERSE,
          "Enable network connectivity check for xCluster",
          "If this flag is true on the source universe, a ping and port accessibility "
              + "check from each node of the target universe to all the source universe nodes will "
              + "be performed",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Duration> xClusterNetworkConnectivityCheckPingCommandTimeout =
      new ConfKeyInfo<>(
          "yb.xcluster.network_connectivity_check.ping_command_timeout",
          ScopeType.UNIVERSE,
          "The timeout used for network connectivity check for xCluster setup",
          "The network connectivity check for xCluster ping all the source nodes from the "
              + "target nodes; this is the timeout used to indicate how long the ping command "
              + "should wait for the response",
          ConfDataType.DurationType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Duration> txnXClusterPitrDefaultRetentionPeriod =
      new ConfKeyInfo<>(
          "yb.xcluster.transactional.pitr.default_retention_period",
          ScopeType.UNIVERSE,
          "Default PITR retention period for txn xCluster",
          "The default retention period used to create PITR configs for transactional "
              + "xCluster replication; it will be used when there is no existing PITR configs "
              + "and it is not specified in the task parameters",
          ConfDataType.DurationType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Duration> txnXClusterPitrDefaultSnapshotInterval =
      new ConfKeyInfo<>(
          "yb.xcluster.transactional.pitr.default_snapshot_interval",
          ScopeType.UNIVERSE,
          "Default PITR snapshot interval for txn xCluster",
          "The default snapshot interval used to create PITR configs for transactional "
              + "xCluster replication; it will be used when there is no existing PITR configs "
              + "and it is not specified in the task parameters",
          ConfDataType.DurationType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Boolean> allowMultipleTxnReplicationConfigs =
      new ConfKeyInfo<>(
          "yb.xcluster.transactional.allow_multiple_configs",
          ScopeType.UNIVERSE,
          "Allow multiple txn replication configs",
          "Allow multiple txn replication configs",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Boolean> skipUpgradeFinalize =
      new ConfKeyInfo<>(
          "yb.upgrade.skip_finalize",
          ScopeType.UNIVERSE,
          "Skip Upgrade Finalize",
          "Skip Auto-flags promotions and ysql upgrade during software upgrade",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.INTERNAL));
  public static final ConfKeyInfo<Boolean> allowConfigureYSQL =
      new ConfKeyInfo<>(
          "yb.configure_db_api.ysql",
          ScopeType.UNIVERSE,
          "Configure YSQL DB API",
          "Allow users to configure YSQL DB API from UI",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.INTERNAL));
  public static final ConfKeyInfo<Boolean> allowConfigureYCQL =
      new ConfKeyInfo<>(
          "yb.configure_db_api.ycql",
          ScopeType.UNIVERSE,
          "Configure YCQL DB API",
          "Allow users to configure YCQL DB API from UI",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.INTERNAL));
  public static final ConfKeyInfo<Duration> waitForReplicationDrainTimeout =
      new ConfKeyInfo<>(
          "yb.xcluster.transactional.wait_for_replication_drain_timeout",
          ScopeType.UNIVERSE,
          "Timeout for the WaitForReplicationDrain subtask",
          "The minimum amount of time that the waitForReplicationDrain subtask waits for the "
              + "replication streams to completely drain from the source to the target universe",
          ConfDataType.DurationType,
          ImmutableList.of(ConfKeyTags.INTERNAL));
  public static final ConfKeyInfo<Boolean> skipBackupMetadataValidation =
      new ConfKeyInfo<>(
          "yb.backup.skip_metadata_validation",
          ScopeType.UNIVERSE,
          "Skip backup metadata validation",
          "Skip backup metadata based validation during restore",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Boolean> alwaysBackupTablespaces =
      new ConfKeyInfo<>(
          "yb.backup.always_backup_tablespaces",
          ScopeType.UNIVERSE,
          "Always backup tablespaces when taking YSQL backup",
          "Always backup tablespaces when taking ysql backups. This is a UI flag"
              + " used to appropriately send 'useTablespaces' parameter to backend in API.",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.INTERNAL));
  public static final ConfKeyInfo<Integer> nodeAgentReinstallParallelism =
      new ConfKeyInfo<>(
          "yb.node_agent.reinstall_parallelism",
          ScopeType.UNIVERSE,
          "Parallelism for Node Agent Reinstallation",
          "Number of parallel node agent reinstallations at a time",
          ConfDataType.IntegerType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Boolean> ldapUniverseSync =
      new ConfKeyInfo<>(
          "yb.security.ldap.ldap_universe_sync",
          ScopeType.UNIVERSE,
          "Sync user-groups between the Universe DB nodes and LDAP Server",
          "If configured, this feature allows users to synchronise user groups configured"
              + " on the upstream LDAP Server with user roles in YBDB nodes associated"
              + " with the universe.",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Boolean> notifyPeerOnRemoval =
      new ConfKeyInfo<>(
          "yb.gflags.notify_peer_of_removal_from_cluster",
          ScopeType.UNIVERSE,
          "Notify Peers in Cluster on Node Removal",
          "Notify peers in cluster on a master node removal",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.INTERNAL));
  public static final ConfKeyInfo<Boolean> alwaysWaitForDataMove =
      new ConfKeyInfo<>(
          "yb.always_wait_for_data_move",
          ScopeType.UNIVERSE,
          "Always wait for data move on remove node",
          "Always run wait for data move during remove node",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.INTERNAL));
  public static final ConfKeyInfo<Boolean> clusterMembershipCheckEnabled =
      new ConfKeyInfo<>(
          "yb.checks.cluster_membership.enabled",
          ScopeType.UNIVERSE,
          "Enable check for cluster membership",
          "If enabled, performs a pre-check to make sure node is not part of master quorum"
              + "and the node does not have any tablets assigned to it in the tserver quorum.",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.INTERNAL));
  public static final ConfKeyInfo<Boolean> checkShellConnectivity =
      new ConfKeyInfo<>(
          "yb.checks.check_shell_connectivity",
          ScopeType.UNIVERSE,
          "Enable shell connectivity check",
          "If enabled, performs a pre-check to verify YSQL/YCQL client connectivity"
              + " before kubernetes software upgrades.",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.INTERNAL));
  public static final ConfKeyInfo<Duration> clusterMembershipCheckTimeout =
      new ConfKeyInfo<>(
          "yb.checks.cluster_membership.timeout",
          ScopeType.UNIVERSE,
          "Cluster membership check timeout",
          "Controls the max time to check that there are no tablets assigned to the node",
          ConfDataType.DurationType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Boolean> skipConfigBasedPreflightValidation =
      new ConfKeyInfo<>(
          "yb.backup.skip_config_based_preflight_validation",
          ScopeType.UNIVERSE,
          "Skip storage config backup/restore preflight validation",
          "Skip preflight validation before backup/scheduled backups/incremental backups/restores."
              + " This skips the storage config/success marker based validations done before B/R.",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.INTERNAL));

  public static final ConfKeyInfo<Boolean> enableDbQueryApi =
      new ConfKeyInfo<>(
          "yb.security.enable_db_query_api",
          ScopeType.UNIVERSE,
          "Enable .../run_query API for the universe",
          "Enables the ability to execute SQL queries through YBA API",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.INTERNAL));
  public static final ConfKeyInfo<Boolean> verifyClusterStateBeforeTask =
      new ConfKeyInfo<>(
          "yb.task.verify_cluster_state",
          ScopeType.UNIVERSE,
          "Verify current cluster state (from db perspective) before running task",
          "Verify current cluster state (from db perspective) before running task",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Duration> xclusterSetupAlterTimeout =
      new ConfKeyInfo<>(
          "yb.xcluster.operation_timeout",
          ScopeType.UNIVERSE,
          "Wait time for xcluster/DR replication setup and edit RPCs",
          "Wait time for xcluster/DR replication setup and edit RPCs.",
          ConfDataType.DurationType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Duration> xclusterBootstrapProducerTimeout =
      new ConfKeyInfo<>(
          "yb.xcluster.bootstrap_producer_timeout",
          ScopeType.UNIVERSE,
          "Maximum timeout for xCluster bootstrap producer RPC call",
          "If the RPC call to create the bootstrap streams on the source universe does not return"
              + " before this timeout, the task will retry with exponential backoff until it"
              + " fails.",
          ConfDataType.DurationType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Duration> xclusterStreamRunningStatusWaitTimeout =
      new ConfKeyInfo<>(
          "yb.xcluster.stream_running_status_wait_timeout",
          ScopeType.UNIVERSE,
          "Maximum timeout for xCluster streams to reach Running status",
          "Maximum timeout to wait for stream statuses associated with xCluster setup tables to "
              + "reach Running before failing the task.",
          ConfDataType.DurationType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Duration> xclusterPauseRpcTimeout =
      new ConfKeyInfo<>(
          "yb.xcluster.pause_rpc_timeout",
          ScopeType.UNIVERSE,
          "Timeout for xCluster Pause RPC call",
          "Timeout for xCluster Pause RPC call; if the SetUniverseReplicationEnabled RPC times out,"
              + " you can increase this runtime config to alleviate the issue",
          ConfDataType.DurationType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Duration> xclusterReplicationPausedWaitTimeout =
      new ConfKeyInfo<>(
          "yb.xcluster.replication_paused_wait_timeout",
          ScopeType.UNIVERSE,
          "Maximum timeout for a paused xCluster replication to stop before a DR failover",
          "A DR failover that restores with PITR waits for every stream of the paused"
              + " replication to report that it has stopped before it reads the xCluster safe"
              + " time to restore to. If they do not stop before this timeout, the failover fails"
              + " on YBDB 2026.2 or later; on older versions, where a stream may never report it"
              + " while the source universe is unreachable, the failover continues. If it is set"
              + " to zero, the failover does not wait. A failover that does not wait for the"
              + " streams to stop can restore to a safe time that is not final.",
          ConfDataType.DurationType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Duration>
      xclusterDbScopedDeleteReplicationOnSourceTimeoutDuringFailover =
          new ConfKeyInfo<>(
              "yb.xcluster.db_scoped.failover.delete_replication_on_source_timeout",
              ScopeType.UNIVERSE,
              "Maximum timeout for delete replication RPC on source during failover",
              "If the source universe is down, this RPC call will time out during failover"
                  + " operation, increasing the failover task execution time; The lower the value,"
                  + " the less time the failover task will take to complete. If it is set to zero,"
                  + " this subtask during failover will be skipped providing a faster failover"
                  + " execution time.",
              ConfDataType.DurationType,
              ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Boolean> dbScopedXClusterCreationEnabled =
      new ConfKeyInfo<>(
          "yb.xcluster.db_scoped.creationEnabled",
          ScopeType.UNIVERSE,
          "Enable xCluster DR Semi-automatic Mode",
          "When enabled, new xCluster DR configurations use Semi-automatic mode.",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Boolean> XClusterDbScopedAutomaticDdlCreationEnabled =
      new ConfKeyInfo<>(
          "yb.xcluster.db_scoped.automatic_ddl.creationEnabled",
          ScopeType.UNIVERSE,
          "Enable xCluster DR Automatic Mode",
          "When this and yb.xcluster.db_scoped.creationEnabled are both enabled, new xCluster DR"
              + " configurations use Automatic mode.",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Boolean> xClusterAutomaticDdlGlobalObjectsCheckEnabled =
      new ConfKeyInfo<>(
          "yb.xcluster.db_scoped.automatic_ddl.global_objects_check.enabled",
          ScopeType.UNIVERSE,
          "Enable global objects check for xCluster DR Automatic Mode",
          "If this flag is true on the source universe, setting up an xCluster DR configuration"
              + " in Automatic mode fails unless every YSQL role and tablespace of the source"
              + " universe also exists on the target universe",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Boolean> leaderlessTabletsCheckEnabled =
      new ConfKeyInfo<>(
          "yb.checks.leaderless_tablets.enabled",
          ScopeType.UNIVERSE,
          "Leaderless tablets check enabled",
          " Whether to run CheckLeaderlessTablets subtask before running universe tasks",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Duration> leaderlessTabletsTimeout =
      new ConfKeyInfo<>(
          "yb.checks.leaderless_tablets.timeout",
          ScopeType.UNIVERSE,
          "Leaderless tablets check timeout",
          "Controls the max time out when performing the CheckLeaderlessTablets subtask",
          ConfDataType.DurationType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Boolean> clockSyncCheckEnabled =
      new ConfKeyInfo<>(
          "yb.wait_for_clock_sync.enabled",
          ScopeType.UNIVERSE,
          "Enable Clock Sync check",
          "Enable Clock Sync check",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Boolean> enableYbcForUniverse =
      new ConfKeyInfo<>(
          "ybc.universe.enabled",
          ScopeType.UNIVERSE,
          "Enable YBC",
          "Enable YBC for universes during software upgrade",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Boolean> useNodesAreSafeToTakeDown =
      new ConfKeyInfo<>(
          "yb.checks.nodes_safe_to_take_down.enabled",
          ScopeType.UNIVERSE,
          "Check if nodes are safe to take down before running upgrades",
          "Check if nodes are safe to take down before running upgrades",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.INTERNAL));

  public static final ConfKeyInfo<Boolean> kmsUniverseKeyPrecheckEnabled =
      new ConfKeyInfo<>(
          "yb.checks.kms_universe_key.enabled",
          ScopeType.UNIVERSE,
          "Check KMS universe key before master restarts",
          "On an encrypted universe, before a task that starts or restarts masters, check that"
              + " YBA can get the active universe key from KMS, and fail the task if it cannot."
              + " Pause also checks, on its first try only. A retry, a rollback of a failed or"
              + " paused task, a master failover, a K8s upgrade with skipMatchWithUserIntent or"
              + " skipNodeChecks, and a K8s edit with skipMatchWithUserIntent (the operator sets"
              + " these on a rerun) skip the check when the key is in the YBA cache.",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Duration> kmsUniverseKeyPrecheckTimeout =
      new ConfKeyInfo<>(
          "yb.checks.kms_universe_key.timeout",
          ScopeType.UNIVERSE,
          "KMS universe key check timeout",
          "How long the KMS universe key check waits for KMS before it fails the task. The task"
              + " usually holds the universe lock while it waits.",
          ConfDataType.DurationType,
          ImmutableList.of(ConfKeyTags.PUBLIC));

  public static final ConfKeyInfo<Boolean> enableComprehensivePrechecks =
      new ConfKeyInfo<>(
          "yb.checks.comprehensive_prechecks.enabled",
          ScopeType.UNIVERSE,
          "Enable comprehensive prechecks",
          "When enabled (default), extra runtime prechecks run during universe create/edit and "
              + "rolling upgrades (e.g. node connectivity and service/command checks). Disable to "
              + "skip these checks.",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.PUBLIC));

  public static final ConfKeyInfo<Duration> comprehensivePrecheckCheckServiceLivenessTimeout =
      new ConfKeyInfo<>(
          "yb.checks.comprehensive_prechecks.check_service_liveness_timeout",
          ScopeType.UNIVERSE,
          "CheckServiceLiveness timeout for comprehensive prechecks",
          "Timeout for CheckServiceLiveness subtasks during comprehensive prechecks "
              + "(universe create/edit and rolling upgrades).",
          ConfDataType.DurationType,
          ImmutableList.of(ConfKeyTags.INTERNAL));

  public static final ConfKeyInfo<Integer> nodesAreSafeToTakeDownParallelism =
      new ConfKeyInfo<>(
          "yb.checks.nodes_safe_to_take_down.parallelism",
          ScopeType.UNIVERSE,
          "Number of threads to use for RPC requests",
          "Number of threads to use for RPC requests",
          ConfDataType.IntegerType,
          ImmutableList.of(ConfKeyTags.INTERNAL));

  public static final ConfKeyInfo<Duration> nodesAreSafeToTakeDownCheckTimeout =
      new ConfKeyInfo<>(
          "yb.checks.nodes_safe_to_take_down.timeout",
          ScopeType.UNIVERSE,
          "Timeout for checking if nodes are safe to take down before running upgrades",
          "Timeout for checking if nodes are safe to take down before running upgrades",
          ConfDataType.DurationType,
          ImmutableList.of(ConfKeyTags.INTERNAL));
  public static final ConfKeyInfo<Integer> targetNodeDiskUsagePercentage =
      new ConfKeyInfo<>(
          "yb.checks.node_disk_size.target_usage_percentage",
          ScopeType.UNIVERSE,
          "Target Node Disk Usage Percentage",
          "Percentage of current disk usage that may consume on the target nodes",
          ConfDataType.IntegerType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Boolean> enableAutoMasterFailover =
      new ConfKeyInfo<>(
          "yb.auto_master_failover.enabled",
          ScopeType.UNIVERSE,
          "Enable Automated Master Failover",
          "Enable Automated Master Failover for universes in background process",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Duration> autoMasterFailoverFollowerLagSoftThreshold =
      new ConfKeyInfo<>(
          "yb.auto_master_failover.master_follower_lag_soft_threshold",
          ScopeType.UNIVERSE,
          "Master Follower Lag Soft Threshold",
          "Master follower lag soft threshold for potential master failure",
          ConfDataType.DurationType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Duration> autoMasterFailoverFollowerLagHardThreshold =
      new ConfKeyInfo<>(
          "yb.auto_master_failover.master_follower_lag_hard_threshold",
          ScopeType.UNIVERSE,
          "Master Follower Lag Hard Threshold",
          "Master follower lag hard threshold for definite master failure",
          ConfDataType.DurationType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Duration> autoMasterFailoverFollowerLagThresholdError =
      new ConfKeyInfo<>(
          "yb.auto_master_failover.master_follower_lag_threshold_error",
          ScopeType.UNIVERSE,
          "Master Follower Lag Soft Threshold Error Limit",
          "Master follower lag soft threshold time error limit",
          ConfDataType.DurationType,
          ImmutableList.of(ConfKeyTags.INTERNAL));
  public static final ConfKeyInfo<Boolean> upgradeBatchRollEnabled =
      new ConfKeyInfo<>(
          "yb.task.upgrade.batch_roll_enabled",
          ScopeType.UNIVERSE,
          "Stop multiple nodes in az simultaneously during upgrade",
          "Stop multiple nodes in az simultaneously during upgrade",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Boolean> upgradeBatchRollK8sEnabled =
      new ConfKeyInfo<>(
          "yb.task.upgrade.batch_roll_enabled_k8s",
          ScopeType.UNIVERSE,
          "Stop multiple nodes in az simultaneously during upgrade (in k8s)",
          "Stop multiple nodes in az simultaneously during upgrade (in k8s)",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Integer> upgradeBatchRollAutoPercent =
      new ConfKeyInfo<>(
          "yb.task.upgrade.batch_roll_auto_percent",
          ScopeType.UNIVERSE,
          "Max percent of nodes to roll simultaneously during upgrade",
          "Max percent of nodes to roll simultaneously during upgrade",
          ConfDataType.IntegerType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Integer> upgradeBatchRollAutoNumber =
      new ConfKeyInfo<>(
          "yb.task.upgrade.batch_roll_auto_number",
          ScopeType.UNIVERSE,
          "Max number of nodes to roll simultaneously during upgrade",
          "Max number of nodes to roll simultaneously during upgrade",
          ConfDataType.IntegerType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Duration> autoMasterFailoverDetectionInterval =
      new ConfKeyInfo<>(
          "yb.auto_master_failover.detect_interval",
          ScopeType.UNIVERSE,
          "Automated Master Failover Detection Interval",
          "Automated master failover detection interval for a universe in background process",
          ConfDataType.DurationType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Duration> autoSyncMasterAddrsTaskDelay =
      new ConfKeyInfo<>(
          "yb.auto_master_failover.sync_master_addrs_task_delay",
          ScopeType.UNIVERSE,
          "Automated Sync Master Addresses Task Delay",
          "Automated sync master addresses task submission delay for a universe in background"
              + " process",
          ConfDataType.DurationType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Boolean> xClusterSyncOnUniverse =
      new ConfKeyInfo<>(
          "yb.xcluster.xcluster_sync_on_universe",
          ScopeType.UNIVERSE,
          "XCluster Sync on Universe",
          "Enable automatic synchronization of XCluster on Universe",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Duration> autoMasterFailoverCooldown =
      new ConfKeyInfo<>(
          "yb.auto_master_failover.cooldown",
          ScopeType.UNIVERSE,
          "Cooldown period for consecutive master failovers",
          "Minimum duration that the platform waits after the last master failover task completion"
              + " before considering the next master failover",
          ConfDataType.DurationType,
          ImmutableList.of(ConfKeyTags.INTERNAL));
  public static final ConfKeyInfo<Integer> autoMasterFailoverMaxTaskRetries =
      new ConfKeyInfo<>(
          "yb.auto_master_failover.max_task_retries",
          ScopeType.UNIVERSE,
          "Max retries for Master Failover Task",
          "Maximum number of times the master failover task will be retried in case of failures,"
              + " before giving up and requiring manual intervention",
          ConfDataType.IntegerType,
          ImmutableList.of(ConfKeyTags.INTERNAL));
  public static final ConfKeyInfo<Integer> cpuUsageAggregationInterval =
      new ConfKeyInfo<>(
          "yb.alert.cpu_usage_interval_secs",
          ScopeType.UNIVERSE,
          "CPU usage alert aggregation interval",
          "CPU usage alert aggregation interval in seconds.",
          ConfDataType.IntegerType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Boolean> healthCheckTimeDrift =
      new ConfKeyInfo<>(
          "yb.health_checks.check_clock_time_drift",
          ScopeType.UNIVERSE,
          "Enable health checks for time drift between nodes",
          "Enable health checks for time drift between nodes.",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Integer> healthCheckTimeDriftWrnThreshold =
      new ConfKeyInfo<>(
          "yb.health_checks.time_drift_wrn_threshold_ms",
          ScopeType.UNIVERSE,
          "Time drift threshold for warning health check",
          "Threshold to raise a warning when time drift exceeds this amount",
          ConfDataType.IntegerType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Integer> healthCheckTimeDriftErrThreshold =
      new ConfKeyInfo<>(
          "yb.health_checks.time_drift_err_threshold_ms",
          ScopeType.UNIVERSE,
          "Time drift threshold for error health check",
          "Threshold to raise a error when time drift exceeds this amount",
          ConfDataType.IntegerType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Integer> pitEnabledBackupsRetentionBufferTimeSecs =
      new ConfKeyInfo<>(
          "yb.backup.pit_enabled_backups_history_retention_buffer_time_secs",
          ScopeType.UNIVERSE,
          "Time in seconds added to history_retention gflag on top of backup frequency",
          "Time in seconds added to history_retention gflag on top of backup frequency. This is to"
              + " accommodate backup upload times etc",
          ConfDataType.IntegerType,
          ImmutableList.of(ConfKeyTags.INTERNAL));
  public static final ConfKeyInfo<Boolean> enableConsistencyCheck =
      new ConfKeyInfo<>(
          "yb.universe.consistency_check.enabled",
          ScopeType.UNIVERSE,
          "Enable consistency check for universe",
          "When enabled, all universe operations will attempt consistency check validation before"
              + " proceeding. Turn off in disaster scenarios to force perform actions.",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Boolean> healthCheckClockSyncServiceRequired =
      new ConfKeyInfo<>(
          "yb.health_checks.clock_sync_service_required",
          ScopeType.UNIVERSE,
          "Fail the the health check if no clock sync service is found",
          "Require chrony or ntp(d) to be installed for health check to pass",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Duration> nodeAgentEnablerInstallTimeout =
      new ConfKeyInfo<>(
          "yb.node_agent.enabler.install_timeout",
          ScopeType.UNIVERSE,
          "Node Agent Enabler Installation Time-out",
          "Node agent enabler installation time-out for the universe",
          ConfDataType.DurationType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Long> consistencyUpdateDelay =
      new ConfKeyInfo<>(
          "yb.universe.consistency_check.update_delay_secs",
          ScopeType.UNIVERSE,
          "Delay after updating consistency check information in YBDB",
          "Introduces a sleep in the PG update query to help simulate testing with unreliable YSQL"
              + " connection",
          ConfDataType.LongType,
          ImmutableList.of(ConfKeyTags.INTERNAL));
  public static final ConfKeyInfo<Boolean> consistencyCheckPendingTest =
      new ConfKeyInfo<>(
          "yb.universe.consistency_check.test_pending",
          ScopeType.UNIVERSE,
          "Test handling of pending consistency check update",
          "YBA will shutdown immediately after updating the DB sequence number but before saving to"
              + " local universe details",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.INTERNAL));
  public static final ConfKeyInfo<Boolean> allowNodeAgentClientMixMode =
      new ConfKeyInfo<>(
          "yb.node_agent.client.allow_mix_mode",
          ScopeType.UNIVERSE,
          "Allow Mix Mode Operations in Universe",
          "Allow node agent and SSH communications to nodes at the same time for the universe.",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.INTERNAL));
  public static final ConfKeyInfo<Duration> nodeAgentEnablerReinstallCooldown =
      new ConfKeyInfo<>(
          "yb.node_agent.enabler.reinstall_cooldown",
          ScopeType.UNIVERSE,
          "Node Agent Enabler Reinstallation Cooldown Period",
          "Node agent enabler reinstallation cooldown period for the universe",
          ConfDataType.DurationType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Boolean> backupOffClusterPitrEnabled =
      new ConfKeyInfo<>(
          "yb.ui.feature_flags.off_cluster_pitr_enabled",
          ScopeType.UNIVERSE,
          "Option for Off-Cluster PITR based Backup Schedule",
          "Enable option for creating backup schedules that support off-cluster PITR",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Boolean> useDBNodesIAMRoleForBackup =
      new ConfKeyInfo<>(
          "yb.backup.s3.use_db_nodes_iam_role_for_backup",
          ScopeType.UNIVERSE,
          "Use S3 IAM roles attached to DB node for Backup/Restore",
          "Use S3 IAM roles attached to DB node for Backup/Restore",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Duration> queuedTaskWaitTime =
      new ConfKeyInfo<>(
          "yb.task.queue_wait_time",
          ScopeType.UNIVERSE,
          "Queue Wait Time for Tasks",
          "Wait time for a queued task before the running task can be evicted forcefully.",
          ConfDataType.DurationType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Boolean> certManagerCommonNameRequired =
      new ConfKeyInfo<>(
          "yb.tls.cert_manager.common_name_required",
          ScopeType.UNIVERSE,
          "Common Name Required for Certificates",
          "If true, YBA will add commonName to the CertificateRequest sent to cert manager.",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Boolean> skipTPsCredsConsistencyCheck =
      new ConfKeyInfo<>(
          "yb.universe.skip_tp_creds_consistency_check",
          ScopeType.UNIVERSE,
          "Skip Telemetry Provider Credential Consistency Check",
          "If true, YBA will skip checking for telemetry provider credential consistency validation"
              + " on the universe, currently only used for AWS and GCP telemetry providers.",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.INTERNAL));
  public static final ConfKeyInfo<Boolean> skipOpentelemetryOperatorCheck =
      new ConfKeyInfo<>(
          "yb.universe.skip_otel_operator_check",
          ScopeType.UNIVERSE,
          "Skip OpenTelemetry Operator Check",
          "If true, YBA will skip checking for Opentelemetry operator installation on the cluster.",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Boolean> skipCpuCgroupCheck =
      new ConfKeyInfo<>(
          "yb.universe.skip_cpu_cgroup_check",
          ScopeType.UNIVERSE,
          "Skip CPU Cgroup Precheck",
          "If true, YBA will skip the on-prem CPU cgroup precheck that verifies the yb-tserver "
              + "is in the yugabyte-db cgroup and that the yugabyte user can create child "
              + "cgroups. This precheck runs during ConfigureDBApis when enabling multi-tenancy "
              + "QoS on an on-prem universe.",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Integer> otelCollectorMaxMemory =
      new ConfKeyInfo<>(
          "yb.universe.otel_collector_max_memory",
          ScopeType.UNIVERSE,
          "Max memory for OpenTelemetry Collector process.",
          "Hard memory limit in MiB for the OpenTelemetry Collector process. Applied as MemoryMax"
              + " in the systemd unit file on VM universes and as the container memory limit on"
              + " the collector sidecar for Kubernetes universes. Set to 0 to leave the collector"
              + " uncapped.",
          ConfDataType.IntegerType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Boolean> otelCollectorFastDisable =
      new ConfKeyInfo<>(
          "yb.universe.otel_collector_fast_disable",
          ScopeType.UNIVERSE,
          "Fast disable of OpenTelemetry Collector",
          "On a universe with the OpenTelemetry Collector installed: if true, turning off all"
              + " telemetry export stops the collector without reinstalling its package. If false,"
              + " YBA runs the full collector install on every node to stop it.",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.INTERNAL));
  public static final ConfKeyInfo<Boolean> otelCollectorStopRootUnit =
      new ConfKeyInfo<>(
          "yb.universe.otel_collector_stop_root_unit",
          ScopeType.UNIVERSE,
          "Stop root-level OpenTelemetry Collector unit",
          "If true, node agent stops and disables a root-level otel-collector unit that runs the"
              + " YBA collector, on each collector install or disable. If false, node agent does"
              + " not touch the root-level unit.",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.INTERNAL));
  public static final ConfKeyInfo<String> masterLogsAdditionalDropPatterns =
      new ConfKeyInfo<>(
          "yb.universe.telemetry.master_logs_additional_drop_patterns",
          ScopeType.UNIVERSE,
          "Additional master log redaction drop patterns",
          "Comma-separated substrings; matching yb-master log lines are dropped before export, on"
              + " top of the hardcoded redaction list.",
          ConfDataType.StringType,
          ImmutableList.of(ConfKeyTags.INTERNAL));
  public static final ConfKeyInfo<Boolean> emitLegacyExportAttributes =
      new ConfKeyInfo<>(
          "yb.universe.telemetry.emit_legacy_export_attributes",
          ScopeType.UNIVERSE,
          "Emit legacy export attributes",
          "If true, the OpenTelemetry collector also emits the legacy yugabyte.-prefixed"
              + " node identity attributes (yugabyte.node_name, .universe_uuid, .region,"
              + " .zone, .node_type, .cloud, .purpose) alongside the canonical"
              + " swamper-aligned names (node_name, universe_uuid, node_region, node_az,"
              + " node_cluster_type, node_cloud, export_purpose). Log payload attributes"
              + " such as yugabyte.log_level and yugabyte.audit_type keep their prefix"
              + " regardless of this flag. Takes effect when the collector config is next"
              + " regenerated, not at flag-change time.",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.INTERNAL));
  public static final ConfKeyInfo<String> tserverLogsAdditionalDropPatterns =
      new ConfKeyInfo<>(
          "yb.universe.telemetry.tserver_logs_additional_drop_patterns",
          ScopeType.UNIVERSE,
          "Additional tserver log redaction drop patterns",
          "Comma-separated substrings; matching yb-tserver log lines are dropped before export, on"
              + " top of the hardcoded redaction list.",
          ConfDataType.StringType,
          ImmutableList.of(ConfKeyTags.INTERNAL));
  public static final ConfKeyInfo<Boolean> allowDisableMasterOnNonMasterNodeSubtask =
      new ConfKeyInfo<>(
          "yb.universe.allow_disable_master_on_non_master_node_subtask",
          ScopeType.UNIVERSE,
          "Allow disable master on non-master node subtask",
          "If true, YBA runs the subtask that stops the YB-Master process on nodes that are not"
              + " master nodes in the cluster configuration or YBA configuration.",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Integer> waitAttemptsForMajorCatalogUpgrade =
      new ConfKeyInfo<>(
          "yb.upgrade.wait_attempts_for_major_catalog_upgrade",
          ScopeType.UNIVERSE,
          "Wait Attempts for major catalog upgrade",
          "Wait Attempts for major catalog upgrade",
          ConfDataType.IntegerType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Integer> pgUpgradeCheckTimeoutSec =
      new ConfKeyInfo<>(
          "yb.upgrade.pg_upgrade_check_timeout_secs",
          ScopeType.UNIVERSE,
          "PG Upgrade Check Timeout",
          "Timeout for pg_upgrade check in seconds",
          ConfDataType.IntegerType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Boolean> allowDisableDBApis =
      new ConfKeyInfo<>(
          "yb.configure_db_api.allow_disable",
          ScopeType.UNIVERSE,
          "Allow users to disable DB APIs",
          "Allow users to disable DB APIs",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Boolean> clockboundCheckEnabled =
      new ConfKeyInfo<>(
          "yb.checks.clockbound.enabled",
          ScopeType.UNIVERSE,
          "Enable Clockbound synchronization check",
          "Enable Clock Sync check",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Duration> clockboundCheckTimeout =
      new ConfKeyInfo<>(
          "yb.checks.clockbound.timeout",
          ScopeType.UNIVERSE,
          "Clockbound synchronization check timeout",
          "Clockbound synchronization check timeout",
          ConfDataType.DurationType,
          ImmutableList.of(ConfKeyTags.PUBLIC));

  public static final ConfKeyInfo<Duration> createTablespacesRetryDelay =
      new ConfKeyInfo<>(
          "yb.task.create_tablespaces.retry_delay",
          ScopeType.UNIVERSE,
          "Delay between failed create tablespaces operation retry",
          "Delay between failed create tablespaces operation retry",
          ConfDataType.DurationType,
          ImmutableList.of(ConfKeyTags.PUBLIC));

  public static final ConfKeyInfo<Duration> createTablespacesRetryTimeout =
      new ConfKeyInfo<>(
          "yb.task.create_tablespaces.retry_timeout",
          ScopeType.UNIVERSE,
          "Timeout for create tablespaces task retries",
          "Timeout for create tablespaces task retries",
          ConfDataType.DurationType,
          ImmutableList.of(ConfKeyTags.PUBLIC));

  public static final ConfKeyInfo<Integer> createTablespacesMinRetries =
      new ConfKeyInfo<>(
          "yb.task.create_tablespaces.min_retries",
          ScopeType.UNIVERSE,
          "Minimal number of retries for create tablespaces task",
          "Minimal number of retries for create tablespaces task",
          ConfDataType.IntegerType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Boolean> unexpectedServersCheckEnabled =
      new ConfKeyInfo<>(
          "yb.health_checks.unexpected_servers_check_enabled",
          ScopeType.UNIVERSE,
          "Whether to alert for unexpected masters/tservers in universe",
          "Whether to alert for unexpected masters/tservers in universe",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Boolean> verifyClusterUUIDOnStart =
      new ConfKeyInfo<>(
          "yb.checks.verify_cluster_uuid.enabled",
          ScopeType.UNIVERSE,
          "Check if process has correct gflag on start",
          "Check if process has correct gflag on start",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.INTERNAL));
  public static final ConfKeyInfo<Boolean> enableNfsBackupPrecheck =
      new ConfKeyInfo<>(
          "yb.backup.enable_nfs_precheck",
          ScopeType.UNIVERSE,
          "Enable NFS Backup precheck",
          "Enable/disable check which verifies free space on NFS mount before backup.",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Long> nfsPrecheckBufferSpace =
      new ConfKeyInfo<>(
          "yb.backup.nfs_precheck_buffer_kb",
          ScopeType.UNIVERSE,
          "NFS precheck buffer space",
          "Amount of space (in KB) we want as buffer for NFS precheck",
          ConfDataType.LongType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Duration> k8sMasterPvcGcReadyTimeout =
      new ConfKeyInfo<>(
          "yb.kubernetes.master_pvc_gc_ready_timeout",
          ScopeType.UNIVERSE,
          "Kubernetes master volume cleanup ready timeout",
          "How long removing unused master volumes after a Kubernetes edit waits for the master"
              + " StatefulSet to have all its pods ready before failing the task",
          ConfDataType.DurationType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Integer> rollingOpsWaitAfterEachPodMs =
      new ConfKeyInfo<>(
          "yb.kubernetes.operator.rolling_ops_wait_after_each_pod_ms",
          ScopeType.UNIVERSE,
          "Wait after each pod restart in rolling operations",
          "Time to wait after each pod restart before restarting the next pod in rolling"
              + " operations",
          ConfDataType.IntegerType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Duration> k8sWaitForPodTimeout =
      new ConfKeyInfo<>(
          "yb.kubernetes.wait_for_pod_timeout",
          ScopeType.UNIVERSE,
          "Kubernetes pod ready timeout",
          "How long a Kubernetes upgrade or edit waits for a restarted pod to become ready"
              + " before failing the task",
          ConfDataType.DurationType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Boolean> revertToPreRolesBehaviour =
      new ConfKeyInfo<>(
          "ybc.revert_to_pre_roles_behaviour",
          ScopeType.UNIVERSE,
          "Backup and restore to use pre roles behaviour",
          "Have YBC use the pre roles backup and restore behaviour",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Boolean> ignoreRestoreErrors =
      new ConfKeyInfo<>(
          "ybc.ignore_restore_errors",
          ScopeType.UNIVERSE,
          "Ignore errors during restore",
          "Have YBC ignore errors during restore. When false, can be overwritten via API",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.INTERNAL));
  public static final ConfKeyInfo<Integer> healthCollectTopKOtherProcessesCount =
      new ConfKeyInfo<>(
          "yb.health_checks.collect_other_processes_memory_count",
          ScopeType.UNIVERSE,
          "Number of non-yba managed processes to collect memory metrics for",
          "Number of non-yba managed processes to collect memory metrics for",
          ConfDataType.IntegerType,
          ImmutableList.of(ConfKeyTags.INTERNAL));
  public static final ConfKeyInfo<Integer> healthCollectTopKOtherProcessesMemThreshold =
      new ConfKeyInfo<>(
          "yb.health_checks.other_processes_memory_threshold_percent",
          ScopeType.UNIVERSE,
          "Threshold of memory percent for non-yba processes",
          "Threshold of memory percent for non-yba processes",
          ConfDataType.IntegerType,
          ImmutableList.of(ConfKeyTags.INTERNAL));
  public static final ConfKeyInfo<Integer> healthPostgresPssCollectionIntervalSecs =
      new ConfKeyInfo<>(
          "yb.health_checks.postgres_pss_collection_interval_secs",
          ScopeType.UNIVERSE,
          "Minimum interval between postgres PSS collections",
          "Minimum interval in seconds between postgres PSS collections by the health check. PSS"
              + " is read from smaps_rollup for every postgres backend, which is costly on nodes"
              + " with many connections. Runs that happen sooner skip PSS and report the last"
              + " collected values. 0 collects PSS on every run, -1 never collects it.",
          ConfDataType.IntegerType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Boolean> enableBackupsDuringDDL =
      new ConfKeyInfo<>(
          "yb.backup.enable_backups_during_ddl",
          ScopeType.UNIVERSE,
          "Enable backups during DDL",
          "Have YBC ysql-dump use read-time as of snapshot time to support backups during DDL",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Boolean> healthCheckTHPSettings =
      new ConfKeyInfo<>(
          "yb.health_checks.check_thp",
          ScopeType.UNIVERSE,
          "Whether to check if correct THP settings are applied",
          "Whether to check if correct Transparent Huge Pages settings are applied",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Long> catalogUpgradeAdminOpsTimeoutMs =
      new ConfKeyInfo<>(
          "yb.upgrade.catalog_upgrade_admin_ops_timeout_ms",
          ScopeType.UNIVERSE,
          "Timeout for catalog upgrade admin operations",
          "Timeout for catalog upgrade admin operations in milliseconds",
          ConfDataType.LongType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Boolean> skipAutoflagsAndYsqlMigrationFilesValidation =
      new ConfKeyInfo<>(
          "yb.upgrade.skip_autoflags_and_ysql_migration_files_validation",
          ScopeType.UNIVERSE,
          "Skip auto flags and YSQL migration files validation",
          "Skip auto flags and YSQL migration files validation",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<String> ysqlMajorUpgradeMinStableDbVersion =
      new ConfKeyInfo<>(
          "yb.upgrade.ysql_major_upgrade_min_stable_db_version",
          ScopeType.UNIVERSE,
          "YSQL major upgrade minimum stable DB version",
          "Minimum DB software version required on stable release tracks before a YSQL major"
              + " version upgrade can proceed. Preview release tracks use a fixed platform"
              + " minimum. Use a valid YBA DB version string (for example 2024.2.3.0-b1).",
          ConfDataType.StringType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Long> ybcPerDiskIoRequestSize =
      new ConfKeyInfo<>(
          "ybc.disk_io_request_size_bytes",
          ScopeType.UNIVERSE,
          "Per disk IO request size",
          "Per disk IO request size during backup/restore in Yb-Controller",
          ConfDataType.LongType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Long> defaultDiskIoReadBytesPerSecond =
      new ConfKeyInfo<>(
          "ybc.default_disk_io_read_bytes_per_sec",
          ScopeType.UNIVERSE,
          "Default disk IO read bytes per second",
          "Default disk IO read bytes per second during backup in Yb-Controller",
          ConfDataType.LongType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Long> defaultDiskIoWriteBytesPerSecond =
      new ConfKeyInfo<>(
          "ybc.default_disk_io_write_bytes_per_sec",
          ScopeType.UNIVERSE,
          "Default disk IO write bytes per second",
          "Default disk IO write bytes per second during restore in Yb-Controller",
          ConfDataType.LongType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Boolean> autoRecoverFromPendingUpgrade =
      new ConfKeyInfo<>(
          "yb.helm.auto_recover_from_pending_upgrade",
          ScopeType.UNIVERSE,
          "Auto Recover from Pending Upgrade",
          "If true, YBA will automatically recover from stuck Helm upgrades before performing Helm"
              + " upgrade operations",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Long> upgradeMasterStagePauseDurationMs =
      new ConfKeyInfo<>(
          "yb.upgrade.upgrade_master_stage_pause_duration_ms",
          ScopeType.UNIVERSE,
          "Upgrade Master Sleep Time Per AZ",
          "Time to sleep after upgrading masters in each AZ",
          ConfDataType.LongType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Long> upgradeTServerStagePauseDurationMs =
      new ConfKeyInfo<>(
          "yb.upgrade.upgrade_tserver_stage_pause_duration_ms",
          ScopeType.UNIVERSE,
          "Upgrade TServer Sleep Time Per AZ",
          "Time to sleep after upgrading tservers in each AZ",
          ConfDataType.LongType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Integer> sleepAfterMasterRestartMs =
      new ConfKeyInfo<>(
          "yb.upgrade.sleep_after_master_restart_ms",
          ScopeType.UNIVERSE,
          "Delay between master restarts in rolling operations",
          "Default delay (ms) between master restarts in rolling operations (Delay Between"
              + " Servers). Used when task params do not override.",
          ConfDataType.IntegerType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Integer> sleepAfterTServerRestartMs =
      new ConfKeyInfo<>(
          "yb.upgrade.sleep_after_tserver_restart_ms",
          ScopeType.UNIVERSE,
          "Delay between tserver restarts in rolling operations",
          "Default delay (ms) between tserver restarts in rolling operations (Delay Between"
              + " Servers). Used when task params do not override.",
          ConfDataType.IntegerType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Boolean> enableNewPerfAdvisorUI =
      new ConfKeyInfo<>(
          "yb.ui.feature_flags.enable_new_perf_advisor_ui",
          ScopeType.UNIVERSE,
          "Enables new Performance Monitoring UI via Performance Tab if universe"
              + " is registered with Perf Advisor Service",
          "Enables new Performance Monitoring UI via Performance Tab",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.INTERNAL));
  // Node Script API configs (Internal)
  public static final ConfKeyInfo<Boolean> nodeScriptEnabled =
      new ConfKeyInfo<>(
          "yb.node_script.enabled",
          ScopeType.UNIVERSE,
          "Enable All Nodes Script APIs",
          "Enables the all node script APIs for this universe",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Boolean> enableCanaryUpgrade =
      new ConfKeyInfo<>(
          "yb.upgrade.enable_canary_upgrade",
          ScopeType.UNIVERSE,
          "Enable Canary Upgrade",
          "Enable canary upgrade for the universe",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Boolean> ociAllowBootVolumeReplaceForMarketplaceBasedImages =
      new ConfKeyInfo<>(
          "yb.oci.allow_boot_volume_replace_for_marketplace_based_images",
          ScopeType.UNIVERSE,
          "Allow OCI boot volume replacement with Marketplace-based images",
          "When enabled, the OCI VM image upgrade precheck no longer blocks Marketplace images or"
              + " custom images built from one. Use only when YBA's record of an image is wrong or"
              + " missing.",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Long> fullMoveRollBatchSize =
      new ConfKeyInfo<>(
          "yb.task.full_move.roll_batch_size",
          ScopeType.UNIVERSE,
          "Number of nodes to move in a given batch during full move",
          "Set numer of nodes to move in a given batch during full move. Default is 0 which means"
              + " no batching, i.e. move all pods in a single go",
          ConfDataType.LongType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Boolean> runImmediateBackupOnResume =
      new ConfKeyInfo<>(
          "yb.backup.run_immediate_backup_on_resume",
          ScopeType.UNIVERSE,
          "Run Immediate Backup On Schedule Resume",
          "When true, resumes a stopped backup schedule by running a full or incremental backup"
              + " immediately instead of waiting for the next scheduled time. This will only change"
              + " the default functionality, and which can still be overwritten with an api"
              + " payload.",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Boolean> allowMultiTenancy =
      new ConfKeyInfo<>(
          "yb.universe.allow_multi_tenancy",
          ScopeType.UNIVERSE,
          "Allow users to enable multi-tenancy",
          "If this flag is enabled, user will be able to enable the multi-tenancy QoS feature on"
              + " universes.",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Duration> flushTabletsTimeoutOnStopTserver =
      new ConfKeyInfo<>(
          "yb.task.flush_tablets_timeout_on_stop_tserver",
          ScopeType.UNIVERSE,
          "Flush Tablets Timeout on Stop TServer",
          "Timeout for flushing tablets when stopping tserver",
          ConfDataType.DurationType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Boolean> multitenancySkipYcqlPrecheck =
      new ConfKeyInfo<>(
          "yb.universe.multitenancy_skip_ycql_precheck",
          ScopeType.UNIVERSE,
          "Skip YCQL precheck when enabling multi-tenancy",
          "If this flag is enabled, the precheck that requires YCQL to be disabled is skipped",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Boolean> allowMultiTenancyTestUi =
      new ConfKeyInfo<>(
          "yb.universe.allow_multi_tenancy_test_ui",
          ScopeType.UNIVERSE,
          "Show multi-tenancy controls in the UI for testing",
          "When true, YugabyteDB Anywhere shows a test UI for multi-tenancy (QoS). API enablement"
              + " still requires yb.universe.allow_multi_tenancy.",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.INTERNAL));
  public static final ConfKeyInfo<Duration> nodeAgentServerWaitTimeout =
      new ConfKeyInfo<>(
          "yb.node_agent.server.wait_timeout",
          ScopeType.UNIVERSE,
          "Node Agent Server Wait Timeout",
          "Timeout for waiting for node agent server to be ready",
          ConfDataType.DurationType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Boolean> k8sNodeExporterEnabled =
      new ConfKeyInfo<>(
          "yb.kubernetes.node_exporter.enabled",
          ScopeType.UNIVERSE,
          "Enable the node_exporter sidecar on Kubernetes universes",
          "Run a node_exporter sidecar in every Kubernetes pod for disk and network metrics."
              + " Pods change at their next Helm operation, for example a Kubernetes overrides"
              + " edit",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
  public static final ConfKeyInfo<Boolean> allowOldGeoPartitionedConversion =
      new ConfKeyInfo<>(
          "yb.universe.allow_old_geo_partitioned_conversion",
          ScopeType.UNIVERSE,
          "Allow converting old geo-partitioned universes to plain universes",
          "When true, the v2 edit universe API accepts a single partition for the primary cluster"
              + " of a universe that is geo-partitioned through a default region, converting it to"
              + " a plain universe. Edits with two or more partitions are always allowed.",
          ConfDataType.BooleanType,
          ImmutableList.of(ConfKeyTags.PUBLIC));
}
