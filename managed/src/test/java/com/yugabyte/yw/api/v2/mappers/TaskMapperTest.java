// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.api.v2.mappers;

import static org.junit.Assert.assertEquals;
import static org.junit.Assert.assertFalse;
import static org.junit.Assert.assertNotNull;
import static org.junit.Assert.assertNull;
import static org.junit.Assert.assertTrue;

import api.v2.mappers.TaskMapper;
import api.v2.models.AZUpgradeState;
import api.v2.models.ExportType;
import api.v2.models.Task;
import api.v2.models.TaskDetails;
import api.v2.models.TaskInfo;
import com.fasterxml.jackson.databind.node.ArrayNode;
import com.fasterxml.jackson.databind.node.ObjectNode;
import com.yugabyte.yw.forms.CustomerTaskFormData;
import com.yugabyte.yw.models.helpers.exporters.audit.AuditLogConfig;
import com.yugabyte.yw.models.helpers.exporters.audit.UniverseLogsExporterConfig;
import com.yugabyte.yw.models.helpers.exporters.audit.YCQLAuditConfig;
import com.yugabyte.yw.models.helpers.exporters.metrics.MetricsExportConfig;
import com.yugabyte.yw.models.helpers.exporters.metrics.ScrapeConfigTargetType;
import com.yugabyte.yw.models.helpers.exporters.query.QueryLogConfig;
import com.yugabyte.yw.models.helpers.exporters.query.YSQLQueryLogConfig;
import java.time.OffsetDateTime;
import java.time.ZoneOffset;
import java.util.Arrays;
import java.util.Date;
import java.util.List;
import java.util.Set;
import java.util.UUID;
import org.junit.Test;
import play.libs.Json;

public class TaskMapperTest {

  @Test
  public void toTask_mapsAllFields() {
    UUID taskUuid = UUID.randomUUID();
    UUID targetUuid = UUID.randomUUID();
    Date createTime = new Date(1_700_000_000_000L);
    Date completionTime = new Date(1_700_000_100_000L);

    CustomerTaskFormData source = new CustomerTaskFormData();
    source.id = taskUuid;
    source.title = "Deleted Universe : test-universe";
    source.target = "Universe";
    source.targetUUID = targetUuid;
    source.type = "Delete";
    source.typeName = "Delete Universe";
    source.correlationId = "corr-123";
    source.details =
        Json.newObject()
            .set("versionNumbers", Json.newObject().put("ybSoftwareVersion", "2.20.0.0"));
    source.createTime = createTime;
    source.completionTime = completionTime;
    source.status = "Success";
    source.percentComplete = 100;
    source.abortable = false;
    source.retryable = true;
    source.canRollback = false;
    source.originalTaskUUID = UUID.fromString("046b6c7f-0b8a-43b9-b35d-6489e6daee91");
    source.userEmail = "admin@example.test";

    Task out = TaskMapper.INSTANCE.toTask(source);

    assertNotNull(out.getInfo());
    TaskInfo info = out.getInfo();
    assertEquals("Deleted Universe : test-universe", info.getTitle());
    assertEquals("Universe", info.getTarget());
    assertEquals(targetUuid, info.getTargetUuid());
    assertEquals("Delete", info.getType());
    assertEquals("Delete Universe", info.getTypeName());
    assertEquals("corr-123", info.getCorrelationId());
    assertNotNull(info.getDetails().getVersionNumbers());
    assertEquals("2.20.0.0", info.getDetails().getVersionNumbers().getYbSoftwareVersion());

    assertEquals(taskUuid, info.getUuid());
    assertEquals("Success", info.getStatus());
    assertEquals(100, info.getPercentComplete().intValue());
    assertFalse(info.getAbortable());
    assertEquals(true, info.getRetryable());
    assertFalse(info.getCanRollback());
    assertEquals(
        UUID.fromString("046b6c7f-0b8a-43b9-b35d-6489e6daee91"), info.getOriginalTaskUuid());
    assertEquals("admin@example.test", info.getUserEmail());
    assertEquals(
        OffsetDateTime.ofInstant(createTime.toInstant(), ZoneOffset.UTC), info.getCreateTime());
    assertEquals(
        OffsetDateTime.ofInstant(completionTime.toInstant(), ZoneOffset.UTC),
        info.getCompletionTime());
  }

  @Test
  public void toTask_omitsOriginalTaskUuidWhenAbsent() {
    CustomerTaskFormData source = new CustomerTaskFormData();
    source.id = UUID.randomUUID();
    source.title = "task";
    source.originalTaskUUID = null;

    Task out = TaskMapper.INSTANCE.toTask(source);

    assertNotNull(out.getInfo());
    assertNull(out.getInfo().getOriginalTaskUuid());
  }

  @Test
  public void toTask_mapsSoftwareUpgradeProgressWithAzUpgradeState() {
    UUID azUuid = UUID.randomUUID();
    UUID clusterUuid = UUID.randomUUID();

    CustomerTaskFormData source = new CustomerTaskFormData();
    source.id = UUID.randomUUID();
    source.title = "Universe : test-universe";
    source.details = softwareUpgradeProgressDetails(azUuid, clusterUuid);

    Task out = TaskMapper.INSTANCE.toTask(source);

    assertNotNull(out.getInfo().getDetails());
    assertNotNull(out.getInfo().getDetails().getSoftwareUpgradeProgress());
    assertEquals(
        1,
        out.getInfo()
            .getDetails()
            .getSoftwareUpgradeProgress()
            .getMasterAzUpgradeStatesList()
            .size());
    AZUpgradeState az =
        out.getInfo()
            .getDetails()
            .getSoftwareUpgradeProgress()
            .getMasterAzUpgradeStatesList()
            .get(0);
    assertEquals(azUuid, az.getAzUuid());
    assertEquals("us-west-1a", az.getAzName());
    assertEquals(clusterUuid, az.getClusterUuid());
    assertEquals(AZUpgradeState.ServerTypeEnum.MASTER, az.getServerType());
    assertEquals(AZUpgradeState.StatusEnum.IN_PROGRESS, az.getStatus());
  }

  private static ObjectNode softwareUpgradeProgressDetails(UUID azUuid, UUID clusterUuid) {
    ObjectNode azState =
        Json.newObject()
            .put("azUUID", azUuid.toString())
            .put("azName", "us-west-1a")
            .put("serverType", "MASTER")
            .put("clusterUUID", clusterUuid.toString())
            .put("status", "IN_PROGRESS");

    ObjectNode progress =
        Json.newObject()
            .put("isCanaryUpgrade", false)
            .<ObjectNode>set("masterAZUpgradeStatesList", Json.newArray().add(azState))
            .set("tserverAZUpgradeStatesList", Json.newArray());

    return Json.newObject().set("softwareUpgradeProgress", progress);
  }

  // Server export types left out of the public v2 enum on purpose.
  private static final Set<String> INTERNAL_EXPORT_TYPES =
      Set.of(
          "MASTER_LOGS",
          "TSERVER_LOGS",
          "YSQL_CONN_MGR_LOGS",
          "NODE_AGENT_LOGS",
          "YNP_LOGS",
          "CONTROLLER_LOGS");

  @Test
  public void everyServerExportTypeIsPublicOrInternal() {
    for (com.yugabyte.yw.models.helpers.telemetry.ExportType t :
        com.yugabyte.yw.models.helpers.telemetry.ExportType.values()) {
      boolean isPublic =
          Arrays.stream(ExportType.values()).anyMatch(v -> v.toString().equals(t.name()));
      assertTrue(
          t + " must be in the v2 ExportType enum or in INTERNAL_EXPORT_TYPES",
          isPublic != INTERNAL_EXPORT_TYPES.contains(t.name()));
    }
  }

  @Test
  public void toTask_keepsOnlyPublicExportTypes() {
    ArrayNode values = Json.newArray();
    Arrays.stream(com.yugabyte.yw.models.helpers.telemetry.ExportType.values())
        .forEach(t -> values.add(t.name()));
    values.add("NOT_A_TYPE");

    assertEquals(
        List.of(ExportType.AUDIT_LOGS, ExportType.QUERY_LOGS, ExportType.METRICS),
        mapDetails(Json.newObject().set("modifiedExportTypes", values)).getModifiedExportTypes());
  }

  @Test
  public void toTask_unknownNestedEnumValuesBecomeNull() {
    ObjectNode details = softwareUpgradeProgressDetails(UUID.randomUUID(), UUID.randomUUID());
    ObjectNode progress = (ObjectNode) details.get("softwareUpgradeProgress");
    progress.put("canaryPauseState", "NOT_A_STATE");
    ((ObjectNode) progress.get("masterAZUpgradeStatesList").get(0)).put("serverType", "CONTROLLER");
    details.set(
        "taskDetails",
        Json.newArray().add(Json.newObject().put("title", "group").put("state", "NOT_A_STATE")));

    TaskDetails out = mapDetails(details);

    assertNull(out.getSoftwareUpgradeProgress().getCanaryPauseState());
    AZUpgradeState az = out.getSoftwareUpgradeProgress().getMasterAzUpgradeStatesList().get(0);
    assertNull(az.getServerType());
    assertEquals(AZUpgradeState.StatusEnum.IN_PROGRESS, az.getStatus());
    assertEquals("group", out.getTaskDetails().get(0).getTitle());
    assertNull(out.getTaskDetails().get(0).getState());
  }

  @Test
  public void toTask_mapsNestedTelemetryConfigs() {
    UUID exporterUuid = UUID.randomUUID();
    YCQLAuditConfig ycql = new YCQLAuditConfig();
    ycql.setEnabled(true);
    ycql.setLogLevel(YCQLAuditConfig.YCQLAuditLogLevel.WARNING);
    UniverseLogsExporterConfig exporter = new UniverseLogsExporterConfig();
    exporter.setExporterUuid(exporterUuid);
    AuditLogConfig audit = new AuditLogConfig();
    audit.setYcqlAuditConfig(ycql);
    audit.setUniverseLogsExporterConfig(List.of(exporter));
    YSQLQueryLogConfig ysqlQuery = new YSQLQueryLogConfig();
    ysqlQuery.setEnabled(true);
    QueryLogConfig query = new QueryLogConfig();
    query.setYsqlQueryLogConfig(ysqlQuery);
    MetricsExportConfig metrics = new MetricsExportConfig();
    metrics.setScrapeConfigTargets(
        Set.of(ScrapeConfigTargetType.NODE_EXPORT, ScrapeConfigTargetType.MASTER_EXPORT));

    TaskDetails out =
        mapDetails(
            Json.newObject()
                .<ObjectNode>set("auditLogConfig", Json.toJson(audit))
                .<ObjectNode>set("queryLogConfig", Json.toJson(query))
                .set("metricsExportConfig", Json.toJson(metrics)));

    assertEquals(true, out.getAuditLogConfig().getExportActive());
    assertEquals(true, out.getAuditLogConfig().getYcqlAuditConfig().getEnabled());
    assertEquals("WARNING", out.getAuditLogConfig().getYcqlAuditConfig().getLogLevel().toString());
    assertEquals(
        exporterUuid,
        out.getAuditLogConfig().getUniverseLogsExporterConfig().get(0).getExporterUuid());
    assertEquals(true, out.getQueryLogConfig().getYsqlQueryLogConfig().getEnabled());
    // Only the 2 stored targets, not the 7 defaults on top.
    List<api.v2.models.ScrapeConfigTargetType> targets =
        out.getMetricsExportConfig().getScrapeConfigTargets();
    assertEquals(2, targets.size());
    assertEquals(
        Set.of(
            api.v2.models.ScrapeConfigTargetType.MASTER_EXPORT,
            api.v2.models.ScrapeConfigTargetType.NODE_EXPORT),
        Set.copyOf(targets));
  }

  @Test
  public void toTask_unknownServerEnumValueInTelemetryConfigBecomesNull() {
    ObjectNode ycql =
        Json.newObject()
            .put("enabled", true)
            .put("logLevel", "NOT_A_LEVEL")
            .set("includedCategories", Json.newArray().add("DDL").add("NOT_A_CATEGORY"));

    api.v2.models.YCQLAuditConfig out =
        mapDetails(
                Json.newObject()
                    .set("auditLogConfig", Json.newObject().set("ycqlAuditConfig", ycql)))
            .getAuditLogConfig()
            .getYcqlAuditConfig();

    assertEquals(true, out.getEnabled());
    assertNull(out.getLogLevel());
    assertEquals(1, out.getIncludedCategories().size());
    assertEquals("DDL", out.getIncludedCategories().iterator().next().toString());
  }

  private static TaskDetails mapDetails(ObjectNode details) {
    CustomerTaskFormData source = new CustomerTaskFormData();
    source.id = UUID.randomUUID();
    source.title = "task";
    source.details = details;
    return TaskMapper.INSTANCE.toTask(source).getInfo().getDetails();
  }

  @Test
  public void toTask_nullDetails() {
    CustomerTaskFormData source = new CustomerTaskFormData();
    source.id = UUID.randomUUID();
    source.title = "task";
    source.details = null;

    Task out = TaskMapper.INSTANCE.toTask(source);

    assertNotNull(out.getInfo());
    assertNull(out.getInfo().getDetails());
  }
}
