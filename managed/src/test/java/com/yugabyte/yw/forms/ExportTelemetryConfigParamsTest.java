// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.forms;

import static org.junit.Assert.assertEquals;
import static org.junit.Assert.assertThrows;
import static org.junit.Assert.assertTrue;
import static org.mockito.ArgumentMatchers.eq;
import static org.mockito.Mockito.when;

import com.yugabyte.yw.commissioner.Common;
import com.yugabyte.yw.common.FakeDBApplication;
import com.yugabyte.yw.common.ModelFactory;
import com.yugabyte.yw.common.PlatformServiceException;
import com.yugabyte.yw.common.export.TelemetryConfig;
import com.yugabyte.yw.models.Customer;
import com.yugabyte.yw.models.TelemetryProvider;
import com.yugabyte.yw.models.Universe;
import com.yugabyte.yw.models.helpers.exporters.audit.AuditLogConfig;
import com.yugabyte.yw.models.helpers.exporters.audit.UniverseLogsExporterConfig;
import com.yugabyte.yw.models.helpers.exporters.audit.YCQLAuditConfig;
import com.yugabyte.yw.models.helpers.exporters.audit.YSQLAuditConfig;
import com.yugabyte.yw.models.helpers.exporters.metrics.MetricsExportConfig;
import com.yugabyte.yw.models.helpers.exporters.metrics.ScrapeConfigTargetType;
import com.yugabyte.yw.models.helpers.exporters.metrics.UniverseMetricsExporterConfig;
import com.yugabyte.yw.models.helpers.exporters.server.MasterLogConfig;
import com.yugabyte.yw.models.helpers.exporters.server.UniverseServerLogsExporterConfig;
import com.yugabyte.yw.models.helpers.telemetry.AWSCloudWatchConfig;
import com.yugabyte.yw.models.helpers.telemetry.DataDogConfig;
import com.yugabyte.yw.models.helpers.telemetry.DynatraceConfig;
import com.yugabyte.yw.models.helpers.telemetry.ExportType;
import com.yugabyte.yw.models.helpers.telemetry.TelemetryProviderConfig;
import java.util.Collections;
import java.util.EnumSet;
import java.util.Map;
import java.util.UUID;
import org.junit.Before;
import org.junit.Test;
import play.mvc.Http.Status;

/**
 * Validation tests for the unified export-telemetry-configs params, focused on the provider
 * capability matrix (PLAT-21973).
 */
public class ExportTelemetryConfigParamsTest extends FakeDBApplication {

  private Customer customer;
  private Universe universe;

  @Before
  public void setUp() {
    customer = ModelFactory.testCustomer();
    universe = ModelFactory.createUniverse(customer.getId());
  }

  @Test
  public void testMetricsExportRejectsLogsOnlyProvider() {
    // CloudWatch is a logs-only sink.
    UUID exporterUuid = mockProvider("cloudwatch-sink", new AWSCloudWatchConfig());
    ExportTelemetryConfigParams params =
        paramsFor(
            TelemetryConfig.builder().metricsExportConfig(metricsConfig(exporterUuid)).build());

    PlatformServiceException exception =
        assertThrows(PlatformServiceException.class, () -> params.verifyParams(universe, true));
    assertEquals(Status.BAD_REQUEST, exception.getHttpStatus());
    assertTrue(
        exception.getMessage(),
        exception
            .getMessage()
            .contains(
                "Exporter 'cloudwatch-sink' of provider type 'AWS_CLOUDWATCH' is not allowed for"
                    + " metrics export"));
  }

  @Test
  public void testAuditLogExportRejectsMetricsOnlyProvider() {
    // Dynatrace is a metrics-only sink.
    UUID exporterUuid = mockProvider("dynatrace-sink", new DynatraceConfig());
    ExportTelemetryConfigParams params =
        paramsFor(TelemetryConfig.builder().auditLogConfig(auditConfig(exporterUuid)).build());

    PlatformServiceException exception =
        assertThrows(PlatformServiceException.class, () -> params.verifyParams(universe, true));
    assertEquals(Status.BAD_REQUEST, exception.getHttpStatus());
    assertTrue(
        exception.getMessage(),
        exception
            .getMessage()
            .contains(
                "Exporter 'dynatrace-sink' of provider type 'DYNATRACE' is not allowed for logs"
                    + " export"));
  }

  @Test
  public void testMasterLogExportRejectsMetricsOnlyProvider() {
    UUID exporterUuid = mockProvider("dynatrace-sink", new DynatraceConfig());
    UniverseServerLogsExporterConfig exporter = new UniverseServerLogsExporterConfig();
    exporter.setExporterUuid(exporterUuid);
    MasterLogConfig masterLogConfig = new MasterLogConfig();
    masterLogConfig.setUniverseLogsExporterConfig(Collections.singletonList(exporter));
    ExportTelemetryConfigParams params =
        paramsFor(TelemetryConfig.builder().masterLogConfig(masterLogConfig).build());

    PlatformServiceException exception =
        assertThrows(PlatformServiceException.class, () -> params.verifyParams(universe, true));
    assertEquals(Status.BAD_REQUEST, exception.getHttpStatus());
    assertTrue(
        exception.getMessage(), exception.getMessage().contains("is not allowed for logs export"));
  }

  @Test
  public void testDualSignalProviderAllowedForBothLogsAndMetrics() {
    // Datadog speaks both signals.
    UUID exporterUuid = mockProvider("datadog-sink", new DataDogConfig());
    ExportTelemetryConfigParams params =
        paramsFor(
            TelemetryConfig.builder()
                .auditLogConfig(auditConfig(exporterUuid))
                .metricsExportConfig(metricsConfig(exporterUuid))
                .build());

    params.verifyParams(universe, true);
  }

  // Accepted whether or not the pods run the node_exporter sidecar: this universe is below its
  // version gate.
  @Test
  public void testKubernetesMetricsExportAcceptsNodeExport() {
    UUID exporterUuid = mockProvider("datadog-sink", new DataDogConfig());
    MetricsExportConfig metricsExportConfig = metricsConfig(exporterUuid);
    metricsExportConfig.setScrapeConfigTargets(
        EnumSet.of(ScrapeConfigTargetType.TSERVER_EXPORT, ScrapeConfigTargetType.NODE_EXPORT));

    paramsFor(TelemetryConfig.builder().metricsExportConfig(metricsExportConfig).build())
        .verifyParams(kubernetesUniverse(), true);
  }

  /** A Kubernetes universe on a DB version with metrics export but without the sidecar. */
  private Universe kubernetesUniverse() {
    Universe kubernetesUniverse =
        ModelFactory.createUniverse("k8s-universe", customer.getId(), Common.CloudType.kubernetes);
    return Universe.saveDetails(
        kubernetesUniverse.getUniverseUUID(),
        u -> {
          UniverseDefinitionTaskParams details = u.getUniverseDetails();
          details.getPrimaryCluster().userIntent.ybSoftwareVersion = "2026.1.2.0-b1";
          u.setUniverseDetails(details);
          u.updateConfig(Map.of(Universe.HELM2_LEGACY, Universe.HelmLegacy.V3.toString()));
        });
  }

  @Test
  public void testAuditLogRetentionRejectedOnKubernetes() {
    Universe k8sUniverse = k8sUniverse();
    ExportTelemetryConfigParams params =
        paramsFor(TelemetryConfig.builder().auditLogConfig(retentionConfig(7, null)).build());
    params.setModifiedExportTypes(Collections.singletonList(ExportType.AUDIT_LOGS));

    PlatformServiceException exception =
        assertThrows(PlatformServiceException.class, () -> params.verifyParams(k8sUniverse, true));
    assertEquals(Status.BAD_REQUEST, exception.getHttpStatus());
    assertTrue(exception.getMessage(), exception.getMessage().contains("retention"));

    params.setTelemetryConfig(
        TelemetryConfig.builder().auditLogConfig(retentionConfig(null, 3)).build());
    assertThrows(PlatformServiceException.class, () -> params.verifyParams(k8sUniverse, true));
  }

  @Test
  public void testAuditLogRetentionAllowedWhenUnsetOrUnchanged() {
    Universe k8sUniverse = k8sUniverse();
    ExportTelemetryConfigParams params =
        paramsFor(TelemetryConfig.builder().auditLogConfig(retentionConfig(0, null)).build());
    params.setModifiedExportTypes(Collections.singletonList(ExportType.AUDIT_LOGS));
    params.verifyParams(k8sUniverse, true);

    // VM universes keep retention.
    params.setTelemetryConfig(
        TelemetryConfig.builder().auditLogConfig(retentionConfig(7, 3)).build());
    params.verifyParams(universe, true);
  }

  // Periods accepted before the check must not block other audit changes, such as the UI
  // re-sending the stored YCQL config while it clears only the YSQL one.
  @Test
  public void testStoredAuditLogRetentionDoesNotBlockAuditChangesOnKubernetes() {
    Universe k8sUniverse =
        Universe.saveDetails(
            k8sUniverse().getUniverseUUID(),
            u -> {
              UniverseDefinitionTaskParams details = u.getUniverseDetails();
              details.getPrimaryCluster().userIntent.auditLogConfig = retentionConfig(7, 3);
              u.setUniverseDetails(details);
            });
    ExportTelemetryConfigParams params =
        paramsFor(TelemetryConfig.builder().auditLogConfig(retentionConfig(7, 3)).build());
    params.setModifiedExportTypes(Collections.singletonList(ExportType.AUDIT_LOGS));
    params.verifyParams(k8sUniverse, true);

    params.setTelemetryConfig(
        TelemetryConfig.builder().auditLogConfig(retentionConfig(0, 3)).build());
    params.verifyParams(k8sUniverse, true);

    params.setTelemetryConfig(
        TelemetryConfig.builder().auditLogConfig(retentionConfig(7, 5)).build());
    assertThrows(PlatformServiceException.class, () -> params.verifyParams(k8sUniverse, true));
  }

  private ExportTelemetryConfigParams paramsFor(TelemetryConfig telemetryConfig) {
    ExportTelemetryConfigParams params = new ExportTelemetryConfigParams();
    params.setUniverseUUID(universe.getUniverseUUID());
    params.setTelemetryConfig(telemetryConfig);
    return params;
  }

  private UUID mockProvider(String name, TelemetryProviderConfig config) {
    UUID uuid = UUID.randomUUID();
    TelemetryProvider provider = new TelemetryProvider();
    provider.setUuid(uuid);
    provider.setCustomerUUID(customer.getUuid());
    provider.setName(name);
    provider.setConfig(config);
    when(mockTelemetryProviderService.getOrBadRequest(eq(uuid))).thenReturn(provider);
    return uuid;
  }

  private static AuditLogConfig auditConfig(UUID exporterUuid) {
    UniverseLogsExporterConfig exporter = new UniverseLogsExporterConfig();
    exporter.setExporterUuid(exporterUuid);
    YSQLAuditConfig ysqlAuditConfig = new YSQLAuditConfig();
    ysqlAuditConfig.setEnabled(true);
    AuditLogConfig auditLogConfig = new AuditLogConfig();
    auditLogConfig.setYsqlAuditConfig(ysqlAuditConfig);
    auditLogConfig.setExportActive(true);
    auditLogConfig.setUniverseLogsExporterConfig(Collections.singletonList(exporter));
    return auditLogConfig;
  }

  private Universe k8sUniverse() {
    return ModelFactory.createK8sUniverseCustomCores(
        "k8s-universe", UUID.randomUUID(), customer.getId(), null, null, false, 1);
  }

  private static AuditLogConfig retentionConfig(Integer ysqlDays, Integer ycqlDays) {
    YSQLAuditConfig ysqlAuditConfig = new YSQLAuditConfig();
    ysqlAuditConfig.setEnabled(true);
    ysqlAuditConfig.setLogRetentionDays(ysqlDays);
    YCQLAuditConfig ycqlAuditConfig = new YCQLAuditConfig();
    ycqlAuditConfig.setEnabled(true);
    ycqlAuditConfig.setLogRetentionDays(ycqlDays);
    AuditLogConfig auditLogConfig = new AuditLogConfig();
    auditLogConfig.setYsqlAuditConfig(ysqlAuditConfig);
    auditLogConfig.setYcqlAuditConfig(ycqlAuditConfig);
    auditLogConfig.setExportActive(false);
    auditLogConfig.setUniverseLogsExporterConfig(Collections.emptyList());
    return auditLogConfig;
  }

  private static MetricsExportConfig metricsConfig(UUID exporterUuid) {
    UniverseMetricsExporterConfig exporter = new UniverseMetricsExporterConfig();
    exporter.setExporterUuid(exporterUuid);
    MetricsExportConfig metricsExportConfig = new MetricsExportConfig();
    metricsExportConfig.setUniverseMetricsExporterConfig(Collections.singletonList(exporter));
    return metricsExportConfig;
  }
}
