// Copyright (c) YugabyteDB, Inc.
package com.yugabyte.yw.api.v2;

import static com.yugabyte.yw.common.AssertHelper.assertPlatformException;
import static org.junit.Assert.assertEquals;
import static org.junit.Assert.assertFalse;
import static org.junit.Assert.assertNotNull;
import static org.junit.Assert.assertNull;
import static org.junit.Assert.assertTrue;
import static org.mockito.ArgumentMatchers.any;
import static org.mockito.ArgumentMatchers.eq;
import static org.mockito.Mockito.lenient;
import static org.mockito.Mockito.never;
import static org.mockito.Mockito.reset;
import static org.mockito.Mockito.verify;
import static org.mockito.Mockito.when;
import static play.test.Helpers.contentAsString;

import com.fasterxml.jackson.databind.JsonNode;
import com.yugabyte.yba.v2.client.ApiClient;
import com.yugabyte.yba.v2.client.ApiException;
import com.yugabyte.yba.v2.client.Configuration;
import com.yugabyte.yba.v2.client.api.UniverseApi;
import com.yugabyte.yba.v2.client.models.ExportTelemetryConfigSpec;
import com.yugabyte.yba.v2.client.models.TelemetryConfig;
import com.yugabyte.yba.v2.client.models.YBATask;
import com.yugabyte.yw.commissioner.Common;
import com.yugabyte.yw.common.FakeDBApplication;
import com.yugabyte.yw.common.ModelFactory;
import com.yugabyte.yw.common.config.CustomerConfKeys;
import com.yugabyte.yw.common.export.ExportTelemetryConfigMapper;
import com.yugabyte.yw.controllers.UniverseControllerTestBase;
import com.yugabyte.yw.forms.ExportTelemetryConfigParams;
import com.yugabyte.yw.forms.ITaskParams;
import com.yugabyte.yw.forms.UpgradeTaskParams;
import com.yugabyte.yw.models.Customer;
import com.yugabyte.yw.models.CustomerTask;
import com.yugabyte.yw.models.ExportTelemetryConfig;
import com.yugabyte.yw.models.TaskInfo;
import com.yugabyte.yw.models.Universe;
import com.yugabyte.yw.models.Users;
import com.yugabyte.yw.models.helpers.TaskType;
import com.yugabyte.yw.models.helpers.exporters.audit.AuditLogConfig;
import com.yugabyte.yw.models.helpers.exporters.audit.UniverseLogsExporterConfig;
import com.yugabyte.yw.models.helpers.exporters.metrics.MetricsExportConfig;
import com.yugabyte.yw.models.helpers.exporters.metrics.UniverseMetricsExporterConfig;
import com.yugabyte.yw.models.helpers.exporters.query.QueryLogConfig;
import com.yugabyte.yw.models.helpers.exporters.query.UniverseQueryLogsExporterConfig;
import io.ebean.DB;
import java.time.Duration;
import java.util.Collections;
import java.util.Date;
import java.util.List;
import java.util.UUID;
import java.util.concurrent.TimeUnit;
import org.junit.Before;
import org.junit.Test;
import org.mockito.ArgumentCaptor;
import play.libs.Json;
import play.mvc.Result;

public class UniverseApiControllerExportTelemetryConfigTest extends UniverseControllerTestBase {

  private Customer customer;
  private int recordedTasks;
  private Universe universe;
  private String authToken;
  private UniverseApi apiClient;

  @Before
  @Override
  public void setUp() {
    // The base setUp, which resets this static mock, does not run.
    reset(mockCommissioner);
    this.customer = ModelFactory.testCustomer();
    Users user = ModelFactory.testUser(customer);
    this.authToken = user.createAuthToken();
    this.universe = ModelFactory.createUniverse(customer.getId());
    // The mock runtime config reads the task retention as zero.
    lenient()
        .when(mockRuntimeConfig.getDuration(CustomerConfKeys.taskGcRetentionDuration.getKey()))
        .thenReturn(Duration.ofDays(5));

    ApiClient v2Client = Configuration.getDefaultApiClient();
    String basePath = String.format("http://localhost:%d/api/v2", port);
    v2Client = v2Client.setBasePath(basePath).addDefaultHeader("X-AUTH-TOKEN", authToken);
    Configuration.setDefaultApiClient(v2Client);
    apiClient = new UniverseApi();
  }

  @Test
  public void getReturnsEmptyTelemetryConfigWhenNoRow() throws ApiException {
    TelemetryConfig resp =
        apiClient.getExportTelemetryConfig(customer.getUuid(), universe.getUniverseUUID());
    assertNotNull(resp);
    assertNull(resp.getAuditLogs());
    assertNull(resp.getQueryLogs());
    assertNull(resp.getMetrics());
  }

  @Test
  public void getReturnsAuditConfigAndOmitsIrrelevantFieldsOnWire() {
    UUID auditExporterUuid = UUID.randomUUID();
    UniverseLogsExporterConfig auditExporter = new UniverseLogsExporterConfig();
    auditExporter.setExporterUuid(auditExporterUuid);
    auditExporter.setAdditionalTags(Collections.singletonMap("env", "test"));
    AuditLogConfig auditConfig = new AuditLogConfig();
    auditConfig.setUniverseLogsExporterConfig(List.of(auditExporter));
    persistTelemetryConfig(
        universe.getUniverseUUID(),
        com.yugabyte.yw.common.export.TelemetryConfig.of(auditConfig, null, null));

    JsonNode body = rawGet();
    JsonNode entry = body.get("audit_logs").get("exporters").get(0);
    assertEquals(auditExporterUuid.toString(), entry.get("exporter_uuid").asText());
    assertEquals("test", entry.get("additional_tags").get("env").asText());
    // Fields not relevant to audit must NOT be present in the JSON output.
    assertFalse("send_batch_max_size leaked into audit response", entry.has("send_batch_max_size"));
    assertFalse("send_batch_size leaked into audit response", entry.has("send_batch_size"));
    assertFalse(
        "send_batch_timeout_seconds leaked into audit response",
        entry.has("send_batch_timeout_seconds"));
    assertFalse("memory_limit_mib leaked into audit response", entry.has("memory_limit_mib"));
    assertFalse(
        "memory_limit_check_interval_seconds leaked into audit response",
        entry.has("memory_limit_check_interval_seconds"));
    assertFalse("metrics_prefix leaked into audit response", entry.has("metrics_prefix"));

    assertTrue(
        "query_logs should be absent",
        body.get("query_logs") == null || body.get("query_logs").isNull());
    assertTrue(
        "metrics should be absent", body.get("metrics") == null || body.get("metrics").isNull());
  }

  @Test
  public void getReturnsQueryConfigWithBatchKeptAndMetricsPrefixOmitted() {
    UniverseQueryLogsExporterConfig queryExporter = new UniverseQueryLogsExporterConfig();
    queryExporter.setExporterUuid(UUID.randomUUID());
    queryExporter.setSendBatchMaxSize(2000);
    queryExporter.setMemoryLimitMib(4096);
    QueryLogConfig queryConfig = new QueryLogConfig();
    queryConfig.setUniverseLogsExporterConfig(List.of(queryExporter));
    persistTelemetryConfig(
        universe.getUniverseUUID(),
        com.yugabyte.yw.common.export.TelemetryConfig.of(null, queryConfig, null));

    JsonNode body = rawGet();
    JsonNode entry = body.get("query_logs").get("exporters").get(0);
    assertEquals(2000, entry.get("send_batch_max_size").asInt());
    assertEquals(4096, entry.get("memory_limit_mib").asInt());
    assertFalse("metrics_prefix leaked into query response", entry.has("metrics_prefix"));
  }

  @Test
  public void requestWithoutOptionalFieldsMatchesItsSavedRow() {
    // Optional exporter fields left out of a v2 request must equal the saved row's defaults, or
    // the handler sees a change in every section and restarts the DB processes.
    String exporter = "[{\"exporter_uuid\": \"" + UUID.randomUUID() + "\"}]";
    String[] sections = {
      "master_logs",
      "tserver_logs",
      "ysql_conn_mgr_logs",
      "node_agent_logs",
      "ynp_logs",
      "controller_logs"
    };
    StringBuilder body = new StringBuilder("{");
    body.append("\"audit_logs\": {\"ysql_audit_config\": {\"enabled\": true}, \"exporters\": ")
        .append(exporter)
        .append("},");
    body.append("\"query_logs\": {\"ysql_query_log_config\": {\"enabled\": true}, \"exporters\": ")
        .append(exporter)
        .append("},");
    body.append("\"metrics\": {\"exporters\": ").append(exporter).append("}");
    for (String section : sections) {
      body.append(",\"").append(section).append("\": {\"exporters\": ").append(exporter);
      body.append("}");
    }
    body.append("}");
    ExportTelemetryConfigParams params = new ExportTelemetryConfigParams();
    ExportTelemetryConfigMapper.fillParams(
        Json.fromJson(Json.parse(body.toString()), api.v2.models.TelemetryConfig.class), params);
    persistTelemetryConfig(universe.getUniverseUUID(), params.getTelemetryConfig());

    ExportTelemetryConfig saved =
        DB.find(ExportTelemetryConfig.class)
            .setUseCache(false)
            .where()
            .eq("universeUuid", universe.getUniverseUUID())
            .findOne();
    assertEquals(
        Collections.emptyList(),
        com.yugabyte.yw.common.export.TelemetryConfig.diff(
            params.getTelemetryConfig(), saved.getTelemetryConfig()));
  }

  // A failed or aborted enable saves no config but can leave collectors and gflags on the nodes,
  // so the disable runs. It restarts the DB processes only if the failed task set gflags.
  @Test
  public void emptyConfigAfterFailedAuditTaskRunsRolling() throws ApiException {
    recordExportTask(universe, TaskInfo.State.Failure, auditTelemetryConfig());
    assertEquals(UpgradeTaskParams.UpgradeOption.ROLLING_UPGRADE, submitEmptyConfig());
  }

  @Test
  public void emptyConfigAfterAbortedMetricsTaskRunsNonRestart() throws ApiException {
    recordExportTask(universe, TaskInfo.State.Aborted, metricsTelemetryConfig());
    assertEquals(UpgradeTaskParams.UpgradeOption.NON_RESTART_UPGRADE, submitEmptyConfig());
  }

  // Every failed task since the last success counts: an older failed audit enable may have
  // restarted some nodes with audit gflags.
  @Test
  public void emptyConfigAfterFailedAuditThenMetricsTasksRunsRolling() throws ApiException {
    recordExportTask(universe, TaskInfo.State.Failure, auditTelemetryConfig());
    recordExportTask(universe, TaskInfo.State.Failure, metricsTelemetryConfig());
    assertEquals(UpgradeTaskParams.UpgradeOption.ROLLING_UPGRADE, submitEmptyConfig());
  }

  @Test
  public void emptyConfigIgnoresFailedTasksBeforeSuccess() throws ApiException {
    recordExportTask(universe, TaskInfo.State.Failure, auditTelemetryConfig());
    recordExportTask(universe, TaskInfo.State.Success, null);
    recordExportTask(universe, TaskInfo.State.Failure, metricsTelemetryConfig());
    assertEquals(UpgradeTaskParams.UpgradeOption.NON_RESTART_UPGRADE, submitEmptyConfig());
  }

  // Task GC may have removed an older failed audit task from a universe older than the retention.
  @Test
  public void emptyConfigOnOldUniverseWithoutSuccessRunsRolling() throws ApiException {
    makeOlderThanTaskRetention(universe);
    recordExportTask(universe, TaskInfo.State.Failure, metricsTelemetryConfig());
    assertEquals(UpgradeTaskParams.UpgradeOption.ROLLING_UPGRADE, submitEmptyConfig());
  }

  @Test
  public void emptyConfigOnOldUniverseAfterSuccessRunsNonRestart() throws ApiException {
    makeOlderThanTaskRetention(universe);
    recordExportTask(universe, TaskInfo.State.Success, null);
    recordExportTask(universe, TaskInfo.State.Failure, metricsTelemetryConfig());
    assertEquals(UpgradeTaskParams.UpgradeOption.NON_RESTART_UPGRADE, submitEmptyConfig());
  }

  private static void makeOlderThanTaskRetention(Universe u) {
    u.setCreationDate(new Date(System.currentTimeMillis() - TimeUnit.DAYS.toMillis(6)));
    u.update();
  }

  @Test
  public void emptyConfigAfterFailedTaskWithUnreadableParamsRunsRolling() throws ApiException {
    recordExportTask(universe, TaskInfo.State.Failure, null);
    assertEquals(UpgradeTaskParams.UpgradeOption.ROLLING_UPGRADE, submitEmptyConfig());
  }

  private UpgradeTaskParams.UpgradeOption submitEmptyConfig() throws ApiException {
    UUID taskUuid = FakeDBApplication.buildTaskInfo(null, TaskType.ConfigureExportTelemetryConfig);
    when(mockCommissioner.submit(eq(TaskType.ConfigureExportTelemetryConfig), any()))
        .thenReturn(taskUuid);
    YBATask resp =
        apiClient.configureExportTelemetryConfig(
            customer.getUuid(),
            universe.getUniverseUUID(),
            new ExportTelemetryConfigSpec().telemetryConfig(new TelemetryConfig()));
    assertEquals(taskUuid, resp.getTaskUuid());
    ArgumentCaptor<ITaskParams> params = ArgumentCaptor.forClass(ITaskParams.class);
    verify(mockCommissioner).submit(eq(TaskType.ConfigureExportTelemetryConfig), params.capture());
    return ((ExportTelemetryConfigParams) params.getValue()).upgradeOption;
  }

  private static com.yugabyte.yw.common.export.TelemetryConfig auditTelemetryConfig() {
    UniverseLogsExporterConfig exporter = new UniverseLogsExporterConfig();
    exporter.setExporterUuid(UUID.randomUUID());
    AuditLogConfig auditConfig = new AuditLogConfig();
    auditConfig.setUniverseLogsExporterConfig(List.of(exporter));
    return com.yugabyte.yw.common.export.TelemetryConfig.of(auditConfig, null, null);
  }

  private static com.yugabyte.yw.common.export.TelemetryConfig metricsTelemetryConfig() {
    UniverseMetricsExporterConfig exporter = new UniverseMetricsExporterConfig();
    exporter.setExporterUuid(UUID.randomUUID());
    MetricsExportConfig metricsConfig = new MetricsExportConfig();
    metricsConfig.setUniverseMetricsExporterConfig(List.of(exporter));
    return com.yugabyte.yw.common.export.TelemetryConfig.of(null, null, metricsConfig);
  }

  @Test
  public void emptyConfigWithoutFailedExportTaskIsRejected() {
    // A clean universe, a K8s universe, and a universe whose last export task succeeded.
    Universe k8sUniverse =
        ModelFactory.createUniverse("k8s", customer.getId(), Common.CloudType.kubernetes);
    Universe succeeded = ModelFactory.createUniverse("succeeded", customer.getId());
    recordExportTask(succeeded, TaskInfo.State.Success, null);
    Universe clean = ModelFactory.createUniverse("clean", customer.getId());
    for (Universe u : List.of(clean, k8sUniverse, succeeded)) {
      Result result = assertPlatformException(() -> postTelemetryConfig(u, "{}"));
      assertEquals(u.getName(), 400, result.status());
      assertTrue(contentAsString(result).contains("No changes to apply"));
    }
    verify(mockCommissioner, never()).submit(any(TaskType.class), any(ITaskParams.class));
  }

  @Test
  public void unchangedConfigWithExportIsRejected() {
    String body =
        "{\"metrics\": {\"exporters\": [{\"exporter_uuid\": \"" + UUID.randomUUID() + "\"}]}}";
    ExportTelemetryConfigParams saved = new ExportTelemetryConfigParams();
    ExportTelemetryConfigMapper.fillParams(
        Json.fromJson(Json.parse(body), api.v2.models.TelemetryConfig.class), saved);
    persistTelemetryConfig(universe.getUniverseUUID(), saved.getTelemetryConfig());

    // A failed export task does not open the check to a config with an export.
    recordExportTask(universe, TaskInfo.State.Failure, null);
    Result result = assertPlatformException(() -> postTelemetryConfig(universe, body));
    assertEquals(400, result.status());
    assertTrue(contentAsString(result).contains("No changes to apply"));
    verify(mockCommissioner, never()).submit(any(TaskType.class), any(ITaskParams.class));
  }

  private Result postTelemetryConfig(Universe u, String telemetryConfig) {
    String path =
        String.format(
            "/api/v2/customers/%s/universes/%s/export-telemetry-configs",
            customer.getUuid(), u.getUniverseUUID());
    return doRequestWithAuthTokenAndBody(
        "POST", path, authToken, Json.parse("{\"telemetry_config\": " + telemetryConfig + "}"));
  }

  // Null failedConfig stores params the handler cannot read as ExportTelemetryConfigParams.
  private void recordExportTask(
      Universe u,
      TaskInfo.State state,
      com.yugabyte.yw.common.export.TelemetryConfig failedConfig) {
    TaskInfo taskInfo = new TaskInfo(TaskType.ConfigureExportTelemetryConfig, null);
    taskInfo.setTaskState(state);
    if (failedConfig == null) {
      taskInfo.setTaskParams(Json.newObject().put("upgradeOption", "NOT_AN_OPTION"));
    } else {
      // As the handler records it at submit time.
      ExportTelemetryConfigParams failedParams = new ExportTelemetryConfigParams();
      failedParams.setTelemetryConfig(failedConfig);
      failedParams.setModifiedExportTypes(
          com.yugabyte.yw.common.export.TelemetryConfig.diff(failedConfig, null));
      taskInfo.setTaskParams(Json.toJson(failedParams));
    }
    taskInfo.setOwner("test-owner");
    taskInfo.save();
    CustomerTask task =
        CustomerTask.create(
            customer,
            u.getUniverseUUID(),
            taskInfo.getUuid(),
            CustomerTask.TargetType.Universe,
            CustomerTask.TaskType.ConfigureExportTelemetryConfig,
            u.getName());
    // Distinct completion times keep the tasks in the order they were recorded.
    task.setCompletionTime(new Date(System.currentTimeMillis() + 1000L * ++recordedTasks));
    task.save();
  }

  private JsonNode rawGet() {
    String path =
        String.format(
            "/api/v2/customers/%s/universes/%s/export-telemetry-configs",
            customer.getUuid(), universe.getUniverseUUID());
    Result result = doRequestWithAuthToken("GET", path, authToken);
    assertEquals(200, result.status());
    return Json.parse(contentAsString(result));
  }

  private static void persistTelemetryConfig(
      UUID universeUuid, com.yugabyte.yw.common.export.TelemetryConfig config) {
    ExportTelemetryConfig row = new ExportTelemetryConfig();
    row.setUniverseUuid(universeUuid);
    row.setTelemetryConfig(config);
    row.save();
  }
}
