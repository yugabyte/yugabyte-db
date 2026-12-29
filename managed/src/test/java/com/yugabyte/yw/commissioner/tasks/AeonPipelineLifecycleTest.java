// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.commissioner.tasks;

import static com.yugabyte.yw.models.TaskInfo.State.Success;
import static org.junit.Assert.assertEquals;
import static org.junit.Assert.assertFalse;
import static org.junit.Assert.assertNull;
import static org.junit.Assert.assertTrue;
import static org.mockito.ArgumentMatchers.any;
import static org.mockito.ArgumentMatchers.anyString;
import static org.mockito.Mockito.mock;
import static org.mockito.Mockito.never;
import static org.mockito.Mockito.times;
import static org.mockito.Mockito.verify;
import static org.mockito.Mockito.when;
import static play.inject.Bindings.bind;

import com.yugabyte.yw.cloud.PublicCloudConstants.Architecture;
import com.yugabyte.yw.commissioner.tasks.upgrade.UpgradeTaskTest;
import com.yugabyte.yw.common.aeon.AeonIntegrationService;
import com.yugabyte.yw.common.aeon.AeonUniverseRegistrar;
import com.yugabyte.yw.common.audit.otel.OtelCollectorConfigGenerator;
import com.yugabyte.yw.common.config.UniverseConfKeys;
import com.yugabyte.yw.common.pa.PaRegistrationMode;
import com.yugabyte.yw.common.pa.PerfAdvisorService;
import com.yugabyte.yw.models.AeonIntegration;
import com.yugabyte.yw.models.PACollector;
import com.yugabyte.yw.models.RuntimeConfigEntry;
import com.yugabyte.yw.models.TaskInfo;
import com.yugabyte.yw.models.Universe;
import com.yugabyte.yw.models.helpers.TaskType;
import com.yugabyte.yw.models.helpers.aeon.AeonIngestKey;
import com.yugabyte.yw.nodeagent.InstallOtelCollectorInput;
import java.util.ArrayList;
import java.util.Date;
import java.util.List;
import java.util.UUID;
import org.junit.Before;
import org.junit.Test;
import org.junit.runner.RunWith;
import org.mockito.ArgumentCaptor;
import org.mockito.junit.MockitoJUnitRunner;
import play.inject.guice.GuiceApplicationBuilder;

/** Registering a universe with an Aeon integration puts the Aeon pipeline on its VM collectors. */
@RunWith(MockitoJUnitRunner.Silent.class)
public class AeonPipelineLifecycleTest extends UpgradeTaskTest {

  private PerfAdvisorService perfAdvisorService;
  private AeonIntegrationService aeonIntegrationService;
  // The registration task registers the universe with YBM first, which is not under test here.
  private AeonUniverseRegistrar aeonUniverseRegistrar;
  private PACollector collector;
  private AeonIntegration integration;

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

  @Override
  @Before
  public void setUp() {
    super.setUp();
    defaultUniverse =
        Universe.saveDetails(
            defaultUniverse.getUniverseUUID(),
            u -> u.getUniverseDetails().arch = Architecture.x86_64);
    RuntimeConfigEntry.upsert(
        defaultUniverse, UniverseConfKeys.validateLocalRelease.getKey(), "false");

    collector = new PACollector();
    collector.setUuid(UUID.randomUUID());
    collector.setCustomerUUID(defaultCustomer.getUuid());
    when(perfAdvisorService.getOrBadRequest(any(), any())).thenReturn(collector);

    Date now = new Date();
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
                    .setId(UUID.randomUUID())
                    .setToken("ingest-token")
                    .setCreateTime(now)
                    .setExpiryTime(new Date(now.getTime() + 86_400_000L)))));
    integration.save();
    when(aeonIntegrationService.getForRegistration(any(), any())).thenReturn(integration);
  }

  private TaskInfo register(PaRegistrationMode mode, UUID aeonIntegrationUuid) throws Exception {
    RegisterUniverseWithPACollector.Params params = new RegisterUniverseWithPACollector.Params();
    params.setUniverseUUID(defaultUniverse.getUniverseUUID());
    params.customerUuid = defaultCustomer.getUuid();
    params.paCollectorUuid = collector.getUuid();
    params.mode = mode;
    params.aeonIntegrationUuid = aeonIntegrationUuid;
    return waitForTask(commissioner.submit(TaskType.RegisterUniverseWithPACollector, params));
  }

  private TaskInfo unregister() throws Exception {
    UnregisterUniverseFromPACollector.Params params =
        new UnregisterUniverseFromPACollector.Params();
    params.setUniverseUUID(defaultUniverse.getUniverseUUID());
    params.customerUuid = defaultCustomer.getUuid();
    params.paCollectorUuid = collector.getUuid();
    return waitForTask(commissioner.submit(TaskType.UnregisterUniverseFromPACollector, params));
  }

  private long subtasks(TaskInfo taskInfo, TaskType type) {
    return taskInfo.getSubTasks().stream().filter(t -> t.getTaskType() == type).count();
  }

  private List<InstallOtelCollectorInput> collectorCalls(int count) {
    ArgumentCaptor<InstallOtelCollectorInput> inputs =
        ArgumentCaptor.forClass(InstallOtelCollectorInput.class);
    verify(mockNodeAgentClient, times(count))
        .runInstallOtelCollector(any(), inputs.capture(), any());
    return inputs.getAllValues();
  }

  private int liveServers() {
    return (int)
        Universe.getOrBadRequest(defaultUniverse.getUniverseUUID()).getNodes().stream()
            .filter(n -> n.isMaster || n.isTserver)
            .count();
  }

  @Test
  public void registeringWithAnIntegrationInstallsTheCollectorOnEveryNode() throws Exception {
    TaskInfo taskInfo = register(PaRegistrationMode.ONLINE, integration.getUuid());

    assertEquals(Success, taskInfo.getTaskState());
    int nodes = liveServers();
    assertEquals(nodes, subtasks(taskInfo, TaskType.ManageOtelCollector));
    for (InstallOtelCollectorInput input : collectorCalls(nodes)) {
      assertFalse(input.getDisableCollector());
      assertFalse(input.getRefreshScriptOnly());
      assertFalse(input.getOtelColConfigFile().isEmpty());
      // The collector reads its ingest key from the secret env node agent writes.
      assertEquals(
          "ingest-token",
          input.getOtelColSecretEnvMap().get(OtelCollectorConfigGenerator.AEON_INGEST_TOKEN_ENV));
    }
    Universe universe = Universe.getOrBadRequest(defaultUniverse.getUniverseUUID());
    assertTrue(universe.getUniverseDetails().otelCollectorEnabled);
    assertEquals(
        integration.currentKey().get().getId(), universe.getUniverseDetails().getAeonIngestKeyId());
    assertEquals(integration.getUuid(), universe.getUniverseDetails().getAeonIntegrationUuid());
    assertEquals(
        Integer.valueOf(15), universe.getUniverseDetails().getPaMetricsScrapeIntervalSec());
  }

  @Test
  public void aLocalRegistrationLeavesTheCollectorAlone() throws Exception {
    TaskInfo taskInfo = register(PaRegistrationMode.BASIC, null);

    assertEquals(Success, taskInfo.getTaskState());
    assertEquals(0, subtasks(taskInfo, TaskType.ManageOtelCollector));
    verify(mockNodeAgentClient, never()).runInstallOtelCollector(any(), any(), anyString());
    Universe universe = Universe.getOrBadRequest(defaultUniverse.getUniverseUUID());
    assertFalse(universe.getUniverseDetails().otelCollectorEnabled);
  }

  @Test
  public void nothingIsInstalledWhileYbaCollectsNoMetricsFromTheUniverse() throws Exception {
    RuntimeConfigEntry.upsert(
        defaultUniverse, UniverseConfKeys.metricsCollectionLevel.getKey(), "off");

    TaskInfo taskInfo = register(PaRegistrationMode.ONLINE, integration.getUuid());

    assertEquals(Success, taskInfo.getTaskState());
    assertEquals(0, subtasks(taskInfo, TaskType.ManageOtelCollector));
    Universe universe = Universe.getOrBadRequest(defaultUniverse.getUniverseUUID());
    assertFalse(universe.getUniverseDetails().otelCollectorEnabled);
    assertNull(universe.getUniverseDetails().getPaMetricsScrapeIntervalSec());
  }

  @Test
  public void unregisteringStopsACollectorThatOnlyRanTheAeonPipeline() throws Exception {
    assertEquals(
        Success, register(PaRegistrationMode.ONLINE, integration.getUuid()).getTaskState());
    int nodes = liveServers();

    TaskInfo taskInfo = unregister();

    assertEquals(Success, taskInfo.getTaskState());
    assertEquals(nodes, subtasks(taskInfo, TaskType.ManageOtelCollector));
    List<InstallOtelCollectorInput> calls = collectorCalls(2 * nodes);
    for (InstallOtelCollectorInput input : calls.subList(nodes, 2 * nodes)) {
      assertTrue(input.getDisableCollector());
    }
    Universe universe = Universe.getOrBadRequest(defaultUniverse.getUniverseUUID());
    assertNull(universe.getUniverseDetails().getAeonIntegrationUuid());
    assertNull(universe.getUniverseDetails().getPaMetricsScrapeIntervalSec());
    assertNull(universe.getUniverseDetails().getAeonIngestKeyId());
  }

  @Test
  public void reRegisteringLocallyRemovesTheAeonPipeline() throws Exception {
    assertEquals(
        Success, register(PaRegistrationMode.ONLINE, integration.getUuid()).getTaskState());
    int nodes = liveServers();

    TaskInfo taskInfo = register(PaRegistrationMode.BASIC, null);

    assertEquals(Success, taskInfo.getTaskState());
    assertEquals(nodes, subtasks(taskInfo, TaskType.ManageOtelCollector));
    List<InstallOtelCollectorInput> calls = collectorCalls(2 * nodes);
    for (InstallOtelCollectorInput input : calls.subList(nodes, 2 * nodes)) {
      assertTrue(input.getDisableCollector());
    }
    assertNull(
        Universe.getOrBadRequest(defaultUniverse.getUniverseUUID())
            .getUniverseDetails()
            .getPaMetricsScrapeIntervalSec());
  }
}
