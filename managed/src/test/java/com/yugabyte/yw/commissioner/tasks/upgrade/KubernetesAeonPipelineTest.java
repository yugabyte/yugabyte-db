// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.commissioner.tasks.upgrade;

import static com.yugabyte.yw.models.TaskInfo.State.Success;
import static org.hamcrest.MatcherAssert.assertThat;
import static org.hamcrest.Matchers.containsString;
import static org.hamcrest.Matchers.not;
import static org.junit.Assert.assertEquals;
import static org.junit.Assert.assertFalse;
import static org.junit.Assert.assertNull;
import static org.junit.Assert.assertTrue;
import static org.mockito.ArgumentMatchers.any;
import static org.mockito.ArgumentMatchers.anyBoolean;
import static org.mockito.ArgumentMatchers.eq;
import static org.mockito.ArgumentMatchers.isNull;
import static org.mockito.Mockito.atLeastOnce;
import static org.mockito.Mockito.mock;
import static org.mockito.Mockito.never;
import static org.mockito.Mockito.verify;
import static org.mockito.Mockito.when;
import static play.inject.Bindings.bind;

import com.yugabyte.yw.common.KubernetesUtil;
import com.yugabyte.yw.common.aeon.AeonIntegrationService;
import com.yugabyte.yw.common.aeon.AeonMetricsExport;
import com.yugabyte.yw.common.aeon.AeonUniverseRegistrar;
import com.yugabyte.yw.common.config.UniverseConfKeys;
import com.yugabyte.yw.common.pa.PaRegistrationMode;
import com.yugabyte.yw.common.pa.PerfAdvisorService;
import com.yugabyte.yw.forms.UpgradeTaskParams;
import com.yugabyte.yw.models.AeonIntegration;
import com.yugabyte.yw.models.PACollector;
import com.yugabyte.yw.models.TaskInfo;
import com.yugabyte.yw.models.Universe;
import com.yugabyte.yw.models.helpers.TaskType;
import com.yugabyte.yw.models.helpers.aeon.AeonIngestKey;
import java.io.File;
import java.nio.charset.Charset;
import java.util.ArrayList;
import java.util.Date;
import java.util.List;
import java.util.UUID;
import org.apache.commons.io.FileUtils;
import org.junit.Before;
import org.junit.Test;
import org.junit.runner.RunWith;
import org.mockito.ArgumentCaptor;
import org.mockito.junit.MockitoJUnitRunner;
import play.inject.guice.GuiceApplicationBuilder;

/** The Aeon pipeline on K8s: pods roll on register and unregister, keys reach them in place. */
@RunWith(MockitoJUnitRunner.class)
public class KubernetesAeonPipelineTest extends KubernetesUpgradeTaskTest {

  private PerfAdvisorService perfAdvisorService;
  private AeonIntegrationService aeonIntegrationService;
  // Registration starts with YBM, which is not under test here.
  private AeonUniverseRegistrar aeonUniverseRegistrar;
  private PACollector collector;
  private AeonIntegration integration;
  private UUID currentKey;

  @Override
  protected GuiceApplicationBuilder configureApplication(GuiceApplicationBuilder builder) {
    perfAdvisorService = mock(PerfAdvisorService.class);
    aeonIntegrationService = mock(AeonIntegrationService.class);
    aeonUniverseRegistrar = mock(AeonUniverseRegistrar.class);
    return super.configureApplication(builder)
        .overrides(bind(PerfAdvisorService.class).toInstance(perfAdvisorService))
        .overrides(bind(AeonIntegrationService.class).toInstance(aeonIntegrationService))
        .overrides(bind(AeonUniverseRegistrar.class).toInstance(aeonUniverseRegistrar));
  }

  @Before
  public void setUp() {
    super.setUp();
    setUnderReplicatedTabletsMock();
    setFollowerLagMock();
    when(mockOperatorStatusUpdaterFactory.create()).thenReturn(mockOperatorStatusUpdater);
    setupUniverseSingleAZ(false, false);
    defaultUniverse =
        Universe.saveDetails(
            defaultUniverse.getUniverseUUID(),
            u ->
                u.getUniverseDetails().getPrimaryCluster().userIntent.ybSoftwareVersion =
                    KubernetesUtil.MIN_VERSION_OTEL_SECRET_FILES_PREVIEW,
            false);
    factory
        .forUniverse(defaultUniverse)
        .setValue(UniverseConfKeys.skipOpentelemetryOperatorCheck.getKey(), "true");
    // The test's YB client cannot answer whether the pods are safe to roll.
    factory.globalRuntimeConf().setValue("yb.checks.nodes_safe_to_take_down.enabled", "false");

    collector = new PACollector();
    collector.setUuid(UUID.randomUUID());
    collector.setCustomerUUID(defaultCustomer.getUuid());
    when(perfAdvisorService.getOrBadRequest(any(), any())).thenReturn(collector);

    Date now = new Date();
    currentKey = UUID.randomUUID();
    integration = new AeonIntegration();
    integration.setUuid(UUID.randomUUID());
    integration.setCustomerUUID(defaultCustomer.getUuid());
    integration.setName("aeon-prod");
    integration.setYbmUrl("https://cloud.example.com");
    integration.setIngestUrl("https://ingest.cloud.example.com");
    integration.setServiceKey("service-key");
    integration.setMetricsScrapeIntervalSec(15);
    integration.setYbmAccountId(UUID.randomUUID());
    integration.setYbmProjectId(UUID.randomUUID());
    integration.setYbmIntegrationId(UUID.randomUUID());
    integration.setCreateTime(now);
    integration.setUpdateTime(now);
    integration.setIngestKeys(
        new ArrayList<>(
            List.of(
                new AeonIngestKey()
                    .setId(currentKey)
                    .setToken("ingest-token")
                    .setCreateTime(now)
                    .setExpiryTime(new Date(now.getTime() + 86_400_000L)))));
    integration.save();
    when(aeonIntegrationService.getForRegistration(any(), any())).thenReturn(integration);
  }

  /** The universe as registered with the integration, its pods running {@code keyOnPods}. */
  private void registered(UUID keyOnPods) {
    defaultUniverse =
        Universe.saveDetails(
            defaultUniverse.getUniverseUUID(),
            u -> {
              u.getUniverseDetails().setPaCollectorUuid(collector.getUuid());
              u.getUniverseDetails().setAeonIntegrationUuid(integration.getUuid());
              u.getUniverseDetails().otelCollectorEnabled = true;
              u.getUniverseDetails().setAeonIngestKeyId(keyOnPods);
              u.getUniverseDetails().setPaMetricsScrapeIntervalSec(15);
            },
            false);
  }

  private static String failure(TaskInfo taskInfo) {
    return taskInfo.getSubTasks().stream()
        .filter(t -> t.getTaskState() != Success)
        .map(t -> t.getTaskType() + ": " + t.getErrorMessage())
        .findFirst()
        .orElse(taskInfo.getErrorMessage());
  }

  private Universe universe() {
    return Universe.getOrBadRequest(defaultUniverse.getUniverseUUID());
  }

  /** The helm overrides of the last release written. */
  private String lastHelmOverrides() throws Exception {
    ArgumentCaptor<String> overrides = ArgumentCaptor.forClass(String.class);
    verify(mockKubernetesManager, atLeastOnce())
        .helmUpgrade(
            any(), any(), any(), any(), any(), overrides.capture(), isNull(), anyBoolean());
    List<String> files = overrides.getAllValues();
    return FileUtils.readFileToString(
        new File(files.get(files.size() - 1)), Charset.defaultCharset());
  }

  @Test
  public void registeringRollsThePodsWithTheAeonPipeline() throws Exception {
    KubernetesRegisterUniverseWithPACollector.Params params =
        new KubernetesRegisterUniverseWithPACollector.Params();
    params.customerUuid = defaultCustomer.getUuid();
    params.paCollectorUuid = collector.getUuid();
    params.mode = PaRegistrationMode.ONLINE;
    params.aeonIntegrationUuid = integration.getUuid();

    TaskInfo taskInfo =
        submitTask(params, TaskType.KubernetesRegisterUniverseWithPACollector, commissioner);

    assertEquals(failure(taskInfo), Success, taskInfo.getTaskState());
    String overrides = lastHelmOverrides();
    assertThat(overrides, containsString("prometheus/aeon"));
    assertThat(overrides, containsString("runOnMaster: true"));
    Universe universe = universe();
    assertEquals(integration.getUuid(), universe.getUniverseDetails().getAeonIntegrationUuid());
    assertTrue(universe.getUniverseDetails().otelCollectorEnabled);
    assertEquals(currentKey, universe.getUniverseDetails().getAeonIngestKeyId());
    assertEquals(
        Integer.valueOf(15), universe.getUniverseDetails().getPaMetricsScrapeIntervalSec());
  }

  @Test
  public void unregisteringRollsThePodsWithoutTheAeonPipeline() throws Exception {
    registered(currentKey);
    KubernetesUnregisterUniverseFromPACollector.Params params =
        new KubernetesUnregisterUniverseFromPACollector.Params();
    params.customerUuid = defaultCustomer.getUuid();
    params.paCollectorUuid = collector.getUuid();

    TaskInfo taskInfo =
        submitTask(params, TaskType.KubernetesUnregisterUniverseFromPACollector, commissioner);

    assertEquals(failure(taskInfo), Success, taskInfo.getTaskState());
    assertThat(lastHelmOverrides(), not(containsString("aeon")));
    Universe universe = universe();
    assertNull(universe.getUniverseDetails().getAeonIngestKeyId());
    assertNull(universe.getUniverseDetails().getPaMetricsScrapeIntervalSec());
  }

  @Test
  public void disablingWithPaMetricsOnSwitchesCollectionOffAndDropsTheAeonPipeline()
      throws Exception {
    collector.setEmbedded(true);
    registered(currentKey);
    KubernetesUnregisterUniverseFromPACollector.Params params =
        new KubernetesUnregisterUniverseFromPACollector.Params();
    params.customerUuid = defaultCustomer.getUuid();
    params.paCollectorUuid = collector.getUuid();

    TaskInfo taskInfo =
        submitTask(params, TaskType.KubernetesUnregisterUniverseFromPACollector, commissioner);

    assertEquals(failure(taskInfo), Success, taskInfo.getTaskState());
    verify(perfAdvisorService)
        .putUniverse(eq(collector), any(), eq(PaRegistrationMode.OFF), isNull());
    verify(perfAdvisorService, never()).deleteUniverse(any(), any(Universe.class));
    assertThat(lastHelmOverrides(), not(containsString("aeon")));
    Universe universe = universe();
    assertEquals(collector.getUuid(), universe.getUniverseDetails().getPaCollectorUuid());
    assertNull(universe.getUniverseDetails().getAeonIntegrationUuid());
    assertNull(universe.getUniverseDetails().getAeonIngestKeyId());
  }

  // The key reaches the pods through the Secret's file; a new interval waits for their restart.
  @Test
  public void aRotatedKeyReachesThePodsWithoutARestart() throws Exception {
    registered(UUID.randomUUID());
    integration.setMetricsScrapeIntervalSec(30);
    integration.update();

    TaskInfo taskInfo =
        submitTask(new UpgradeTaskParams(), TaskType.KubernetesUpdateAeonIngestKey, commissioner);

    assertEquals(failure(taskInfo), Success, taskInfo.getTaskState());
    assertThat(lastHelmOverrides(), containsString("prometheus/aeon"));
    Universe universe = universe();
    assertEquals(currentKey, universe.getUniverseDetails().getAeonIngestKeyId());
    assertEquals(
        Integer.valueOf(15), universe.getUniverseDetails().getPaMetricsScrapeIntervalSec());
  }

  @Test
  public void theAeonPipelineWaitsForChartsThatMountTheSecretAsFiles() {
    AeonMetricsExport aeonMetricsExport = app.injector().instanceOf(AeonMetricsExport.class);
    assertTrue(aeonMetricsExport.allowed(universe()));

    defaultUniverse =
        Universe.saveDetails(
            defaultUniverse.getUniverseUUID(),
            u ->
                u.getUniverseDetails().getPrimaryCluster().userIntent.ybSoftwareVersion =
                    "2.31.0.0-b1",
            false);

    assertFalse(aeonMetricsExport.allowed(universe()));
    assertFalse(
        aeonMetricsExport.registrationChangesPipeline(
            universe(), PaRegistrationMode.ONLINE, integration.getUuid()));
  }

  // Only a registration that adds, removes or moves the pipeline rolls the pods.
  @Test
  public void onlyRegistrationsThatChangeThePipelineRollThePods() {
    AeonMetricsExport aeonMetricsExport = app.injector().instanceOf(AeonMetricsExport.class);
    assertTrue(
        aeonMetricsExport.registrationChangesPipeline(
            universe(), PaRegistrationMode.ONLINE, integration.getUuid()));

    registered(currentKey);

    assertFalse(
        aeonMetricsExport.registrationChangesPipeline(
            universe(), PaRegistrationMode.ONLINE, integration.getUuid()));
    assertTrue(
        aeonMetricsExport.registrationChangesPipeline(universe(), PaRegistrationMode.BASIC, null));
  }
}
