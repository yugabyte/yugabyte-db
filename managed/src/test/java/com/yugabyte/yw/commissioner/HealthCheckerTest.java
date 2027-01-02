// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.commissioner;

import static com.yugabyte.yw.common.metrics.MetricService.buildMetricTemplate;
import static org.hamcrest.MatcherAssert.assertThat;
import static org.hamcrest.Matchers.contains;
import static org.hamcrest.Matchers.equalTo;
import static org.hamcrest.Matchers.hasSize;
import static org.hamcrest.Matchers.notNullValue;
import static org.hamcrest.Matchers.nullValue;
import static org.junit.Assert.assertEquals;
import static org.junit.Assert.assertFalse;
import static org.junit.Assert.assertNotNull;
import static org.junit.Assert.assertNull;
import static org.junit.Assert.assertTrue;
import static org.mockito.ArgumentMatchers.*;
import static org.mockito.Mockito.atLeastOnce;
import static org.mockito.Mockito.clearInvocations;
import static org.mockito.Mockito.doAnswer;
import static org.mockito.Mockito.doThrow;
import static org.mockito.Mockito.mock;
import static org.mockito.Mockito.never;
import static org.mockito.Mockito.spy;
import static org.mockito.Mockito.times;
import static org.mockito.Mockito.verify;
import static org.mockito.Mockito.when;

import com.fasterxml.jackson.databind.node.ObjectNode;
import com.google.common.collect.ImmutableList;
import com.google.common.collect.ImmutableMap;
import com.typesafe.config.Config;
import com.yugabyte.yw.commissioner.Common.CloudType;
import com.yugabyte.yw.common.ApiUtils;
import com.yugabyte.yw.common.AssertHelper;
import com.yugabyte.yw.common.ConfigHelper;
import com.yugabyte.yw.common.EmailFixtures;
import com.yugabyte.yw.common.EmailHelper;
import com.yugabyte.yw.common.FakeDBApplication;
import com.yugabyte.yw.common.ModelFactory;
import com.yugabyte.yw.common.NodeAgentClient;
import com.yugabyte.yw.common.NodeUniverseContext;
import com.yugabyte.yw.common.NodeUniverseManager;
import com.yugabyte.yw.common.PlacementInfoUtil;
import com.yugabyte.yw.common.PlatformScheduler;
import com.yugabyte.yw.common.ShellResponse;
import com.yugabyte.yw.common.TestUtils;
import com.yugabyte.yw.common.aeon.AeonMetricsExport;
import com.yugabyte.yw.common.alerts.MaintenanceService;
import com.yugabyte.yw.common.config.GlobalConfKeys;
import com.yugabyte.yw.common.config.RuntimeConfGetter;
import com.yugabyte.yw.common.config.RuntimeConfigFactory;
import com.yugabyte.yw.common.config.UniverseConfKeys;
import com.yugabyte.yw.common.config.impl.RuntimeConfig;
import com.yugabyte.yw.common.metrics.MetricService;
import com.yugabyte.yw.common.services.YBClientService;
import com.yugabyte.yw.forms.AlertingData;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams.Cluster;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams.UserIntent;
import com.yugabyte.yw.models.AccessKey;
import com.yugabyte.yw.models.AvailabilityZone;
import com.yugabyte.yw.models.Customer;
import com.yugabyte.yw.models.HealthCheck;
import com.yugabyte.yw.models.HealthCheck.Details.NodeData;
import com.yugabyte.yw.models.Metric;
import com.yugabyte.yw.models.MetricKey;
import com.yugabyte.yw.models.NodeAgent;
import com.yugabyte.yw.models.Provider;
import com.yugabyte.yw.models.Region;
import com.yugabyte.yw.models.Universe;
import com.yugabyte.yw.models.configs.CustomerConfig;
import com.yugabyte.yw.models.filters.MetricFilter;
import com.yugabyte.yw.models.helpers.CloudSpecificInfo;
import com.yugabyte.yw.models.helpers.DeviceInfo;
import com.yugabyte.yw.models.helpers.NodeDetails;
import com.yugabyte.yw.models.helpers.PlacementInfo;
import com.yugabyte.yw.models.helpers.PlatformMetrics;
import com.yugabyte.yw.models.helpers.TaskType;
import com.yugabyte.yw.nodeagent.HealthCheckInput;
import com.yugabyte.yw.nodeagent.HealthCheckOutput;
import io.ebean.Model;
import jakarta.mail.MessagingException;
import java.nio.file.Files;
import java.nio.file.Paths;
import java.time.Duration;
import java.time.Instant;
import java.util.*;
import java.util.Set;
import java.util.concurrent.CompletableFuture;
import java.util.concurrent.ConcurrentHashMap;
import java.util.concurrent.CopyOnWriteArrayList;
import java.util.concurrent.ExecutorService;
import java.util.concurrent.atomic.AtomicReference;
import java.util.function.Function;
import java.util.regex.Matcher;
import java.util.regex.Pattern;
import java.util.stream.Collectors;
import junitparams.JUnitParamsRunner;
import junitparams.Parameters;
import org.apache.commons.lang3.StringUtils;
import org.junit.Before;
import org.junit.Rule;
import org.junit.Test;
import org.junit.runner.RunWith;
import org.mockito.ArgumentCaptor;
import org.mockito.Mock;
import org.mockito.junit.MockitoJUnit;
import org.mockito.junit.MockitoRule;
import play.Environment;
import play.libs.Json;

@RunWith(JUnitParamsRunner.class)
public class HealthCheckerTest extends FakeDBApplication {

  @Rule public MockitoRule rule = MockitoJUnit.rule();

  private static final String YB_ALERT_TEST_EMAIL = "test@yugabyte.com";
  private static final String dummyCheck = "check";
  private static final String NODE_EXPORTER_CHECK_NAME = "Node exporter";

  private HealthChecker healthChecker;

  @Mock private Config mockConfig;
  @Mock private PlatformScheduler mockPlatformScheduler;
  @Mock private ExecutorService executorService;
  @Mock private ConfigHelper mockConfigHelper;

  private Customer defaultCustomer;
  private Provider defaultProvider;
  private Provider kubernetesProvider;

  private Universe universe;
  private AccessKey accessKey;
  private CustomerConfig customerConfig;

  private HealthCheckerReport report;

  @Mock private EmailHelper mockEmailHelper;

  private MetricService metricService;

  @Mock Config mockRuntimeConfig;

  @Mock RuntimeConfigFactory mockruntimeConfigFactory;
  @Mock RuntimeConfGetter mockConfGetter;
  @Mock Config mockConfigUniverseScope;
  @Mock private NodeUniverseManager mockNodeUniverseManager;
  @Mock private MaintenanceService mockMaintenanceService;
  @Mock private NodeAgentClient mockNodeAgentClient;

  @Before
  public void setUp() {
    defaultCustomer = ModelFactory.testCustomer();
    defaultProvider = ModelFactory.awsProvider(defaultCustomer);
    kubernetesProvider = ModelFactory.kubernetesProvider(defaultCustomer);

    report = spy(new HealthCheckerReport());

    when(mockRuntimeConfig.getInt("yb.health.max_num_parallel_checks")).thenReturn(11);
    when(mockruntimeConfigFactory.forUniverse(any())).thenReturn(mockConfigUniverseScope);
    when(mockConfigUniverseScope.getInt("yb.health.max_num_parallel_node_checks")).thenReturn(10);
    when(mockConfGetter.getConfForScope(any(Universe.class), eq(UniverseConfKeys.dbReadWriteTest)))
        .thenReturn(true);
    when(mockConfGetter.getConfForScope(
            any(Universe.class), eq(UniverseConfKeys.ysqlshConnectivityTest)))
        .thenReturn(true);
    when(mockConfGetter.getConfForScope(
            any(Universe.class), eq(UniverseConfKeys.cqlshConnectivityTest)))
        .thenReturn(true);
    when(mockConfGetter.getConfForScope(any(Universe.class), eq(UniverseConfKeys.healthLogOutput)))
        .thenReturn(false);
    when(mockConfGetter.getConfForScope(any(Universe.class), eq(UniverseConfKeys.enableTriggerAPI)))
        .thenReturn(false);
    when(mockConfGetter.getConfForScope(
            any(Universe.class), eq(UniverseConfKeys.healthCheckTimeDrift)))
        .thenReturn(false);
    when(mockConfGetter.getConfForScope(
            any(Universe.class), eq(UniverseConfKeys.nodeCheckTimeoutSec)))
        .thenReturn(1);
    when(mockConfGetter.getConfForScope(
            any(Universe.class), eq(UniverseConfKeys.nodeCheckTimeoutDdlSec)))
        .thenReturn(1);
    when(mockConfGetter.getConfForScope(
            any(Universe.class), eq(UniverseConfKeys.ddlAtomicityCheckEnabled)))
        .thenReturn(true);
    when(mockConfGetter.getConfForScope(
            any(Universe.class), eq(UniverseConfKeys.ddlAtomicityIntervalSec)))
        .thenReturn(3600);
    when(mockConfGetter.getConfForScope(
            any(Universe.class), eq(UniverseConfKeys.healthCollectTopKOtherProcessesCount)))
        .thenReturn(0);
    when(mockConfGetter.getConfForScope(
            any(Universe.class), eq(UniverseConfKeys.healthCollectTopKOtherProcessesMemThreshold)))
        .thenReturn(0);
    when(mockConfGetter.getConfForScope(
            any(Universe.class), eq(UniverseConfKeys.healthPostgresPssCollectionIntervalSecs)))
        .thenReturn(0);
    when(mockConfGetter.getConfForScope(
            any(Universe.class), eq(UniverseConfKeys.healthCheckTHPSettings)))
        .thenReturn(false);
    when(mockConfGetter.getGlobalConf(eq(GlobalConfKeys.backwardCompatibleDate))).thenReturn(false);
    when(mockConfGetter.getGlobalConf(eq(GlobalConfKeys.enableYnpVersionCheck))).thenReturn(true);
    // Keep existing tests on the shell path; node-agent path is covered by dedicated tests.
    when(mockConfGetter.getGlobalConf(eq(GlobalConfKeys.nodeAgentHealthCheckerDisabled)))
        .thenReturn(true);
    // Default YBA health interval; node-agent schedule/idle are derived from this.
    when(mockConfig.getLong("yb.health.check_interval_ms")).thenReturn(300_000L);
    when(mockFileHelperService.createTempFile(anyString(), anyString()))
        .thenAnswer(
            i -> {
              String fileName = i.getArgument(0);
              String fileExtension = i.getArgument(1);
              return Files.createTempFile(Paths.get("/tmp"), fileName, fileExtension);
            });
    doAnswer(
            i -> {
              Runnable runnable = i.getArgument(0);
              runnable.run();
              return null;
            })
        .when(executorService)
        .execute(any(Runnable.class));

    when(mockConfigHelper.getConfig(ConfigHelper.ConfigType.YugawareMetadata))
        .thenReturn(Collections.emptyMap());

    metricService = app.injector().instanceOf(MetricService.class);

    // Finally setup the mocked instance.
    healthChecker =
        new HealthChecker(
            app.injector().instanceOf(Environment.class),
            mockConfig,
            mockPlatformScheduler,
            report,
            mockEmailHelper,
            metricService,
            mockruntimeConfigFactory,
            mockConfGetter,
            null,
            mockNodeUniverseManager,
            executorService,
            executorService,
            executorService,
            executorService,
            mockFileHelperService,
            mockMaintenanceService,
            app.injector().instanceOf(YBClientService.class),
            mockConfigHelper,
            mockNodeAgentClient,
            mock(AeonMetricsExport.class)) {
          @Override
          RuntimeConfig<Model> getRuntimeConfig() {
            return new RuntimeConfig<>(mockRuntimeConfig, (t, e) -> {});
          }
        };
    healthChecker.initialize();
  }

  private Universe setupUniverse(String name) {
    AccessKey.KeyInfo keyInfo = new AccessKey.KeyInfo();
    keyInfo.sshPort = 3333;
    accessKey = AccessKey.create(defaultProvider.getUuid(), "key-" + name, keyInfo);

    universe = ModelFactory.createUniverse(name, defaultCustomer.getId());
    // Universe modifies customer, so we need to refresh our in-memory view of this reference.
    defaultCustomer = Customer.get(defaultCustomer.getUuid());

    UniverseDefinitionTaskParams.UserIntent userIntent =
        universe.getUniverseDetails().getPrimaryCluster().userIntent;
    TestUtils.existingProviderInitializer(userIntent).setAccessCode(accessKey.getKeyCode());
    userIntent.numNodes = 3;
    return Universe.saveDetails(
        universe.getUniverseUUID(), ApiUtils.mockUniverseUpdater(userIntent));
  }

  private Universe setupK8sUniverse(String name) {
    Region r = Region.create(kubernetesProvider, "region-1", "PlacementRegion-1", "default-image");
    AvailabilityZone az = AvailabilityZone.createOrThrow(r, "az-1", "PlacementAZ-1", "subnet-1");
    PlacementInfo pi = new PlacementInfo();
    PlacementInfoUtil.addPlacementZone(az.getUuid(), pi);
    Map<String, String> config = new HashMap<>();
    config.put("KUBECONFIG", "foo");
    kubernetesProvider.setConfigMap(config);
    kubernetesProvider.save();
    // Universe modifies customer, so we need to refresh our in-memory view of this reference.
    defaultCustomer = Customer.get(defaultCustomer.getUuid());
    universe =
        ModelFactory.createUniverse(
            name, UUID.randomUUID(), defaultCustomer.getId(), Common.CloudType.kubernetes, pi);
    return Universe.saveDetails(
        universe.getUniverseUUID(), ApiUtils.mockUniverseUpdaterWithActiveYSQLNode(az.getUuid()));
  }

  private AlertingData setupAlertingData(
      String alertingEmail, boolean sendAlertsToYb, boolean reportOnlyErrors) {

    AlertingData data = new AlertingData();
    data.sendAlertsToYb = sendAlertsToYb;
    data.alertingEmail = alertingEmail;
    data.reportOnlyErrors = reportOnlyErrors;

    if (null == customerConfig) {
      // Setup alerting data.
      customerConfig =
          CustomerConfig.createAlertConfig(defaultCustomer.getUuid(), Json.toJson(data));
      customerConfig.save();
    } else {
      customerConfig.setData((ObjectNode) Json.toJson(data));
      customerConfig.update();
    }
    return data;
  }

  private Universe setupDisabledAlertsConfig(String email, long disabledUntilSecs) {
    Universe u = setupUniverse("univ1");
    setupAlertingData(email, false, false);
    Map<String, String> config = new HashMap<>();
    config.put(Universe.DISABLE_ALERTS_UNTIL, Long.toString(disabledUntilSecs));
    u.updateConfig(config);
    u.save();
    return u;
  }

  private void verifyNodeUniverseManager(int uploads, int commands) {
    verify(mockNodeUniverseManager, times(uploads))
        .uploadFileToNode(any(NodeUniverseContext.class), any(), any(), any());
    verify(mockNodeUniverseManager, times(commands))
        .runCommand(any(NodeUniverseContext.class), anyList());
  }

  private void verifyK8sHealthManager() {
    ArgumentCaptor<List<String>> command = ArgumentCaptor.forClass(List.class);
    verify(mockNodeUniverseManager, times(1))
        .runCommand(any(NodeUniverseContext.class), command.capture());
    // TODO assert
  }

  private void testSingleUniverse(
      Universe u, String expectedEmail, boolean shouldFail, int invocationsCount) {
    testSingleUniverse(u, expectedEmail, shouldFail, invocationsCount, u.getNodes().size() * 2);
  }

  private void testSingleUniverse(
      Universe u, String expectedEmail, boolean shouldFail, int invocationsCount, int uploadCount) {
    setupAlertingData(expectedEmail, false, false);
    healthChecker.checkSingleUniverse(
        new HealthChecker.CheckSingleUniverseParams(
            u, defaultCustomer, true, false, false, expectedEmail, false /*runImmediately*/));
    verifyNodeUniverseManager(uploadCount, invocationsCount * u.getNodes().size());

    u.getNodes()
        .forEach(
            node -> {
              assertCheckStatusMetricValue(node.cloudInfo.private_ip, "Node", !shouldFail);
              if (!shouldFail) {
                assertCheckStatusMetricValue(node.cloudInfo.private_ip, dummyCheck, false);
              } else {
                assertCheckStatusMetricValue(node.cloudInfo.private_ip, dummyCheck, null);
              }
            });
  }

  private void assertCheckStatusMetricValue(String node, String checkName, Boolean value) {
    Metric checkStatusMetric =
        metricService.get(
            MetricKey.builder()
                .customerUuid(defaultCustomer.getUuid())
                .name(PlatformMetrics.YB_UNIV_HEALTH_STATUS.getMetricName())
                .sourceUuid(universe.getUniverseUUID())
                .sourceLabel(HealthCheckMetrics.kNodeLabel, node)
                .sourceLabel(HealthCheckMetrics.kCheckLabel, checkName)
                .build());

    if (value == null) {
      assertThat(checkStatusMetric, nullValue());
    } else {
      Double val = checkStatusMetric.getValue();
      assertEquals(val.intValue(), value ? 0 : 1);
    }
  }

  private void testSingleK8sUniverse(Universe u) {
    healthChecker.checkSingleUniverse(
        new HealthChecker.CheckSingleUniverseParams(
            u, defaultCustomer, true, false, false, null, false /*runImmediately*/));
    verifyK8sHealthManager();
  }

  private void validateNoDevopsCall() {
    healthChecker.checkCustomer(defaultCustomer);
    verifyNodeUniverseManager(0, 0);
  }

  @Test
  public void testCheckSingleUniverse_NoEmail() {
    mockBadHealthResponse();
    Universe u = setupUniverse("univ1");
    setupAlertingData(null, false, false);
    testSingleUniverse(u, null, false, 1);
  }

  @Test
  public void testCheckStatusMetricsCleaned() {
    mockBadHealthResponse();
    Universe u = setupUniverse("univ1");
    setupAlertingData(null, false, false);
    testSingleUniverse(u, null, false, 1);

    ShellResponse dummyShellResponseFail = ShellResponse.create(1, "Should error");
    doAnswer(i -> dummyShellResponseFail)
        .when(mockNodeUniverseManager)
        .runCommand(any(NodeUniverseContext.class), anyList());

    testSingleUniverse(u, null, true, 2);
  }

  @Test
  public void testCheckSingleUniverse_K8s_NoEmail() {
    Universe u = setupK8sUniverse("univ1");
    setupAlertingData(null, false, false);
    testSingleK8sUniverse(u);
  }

  // With the node_exporter sidecar on, the health script in the DB container cannot see the
  // sidecar's process, so it reports node_exporter as not running and YBA publishes the node
  // metrics, as on master.
  @Test
  public void testCheckSingleUniverse_K8s_SidecarNotSeenPublishesNodeMetrics() {
    Universe u = setupK8sUniverse("univ1");
    setupAlertingData(null, false, false);
    mockHealthResponseWithNodeMetrics();

    runHealthCheck(u);

    assertTrue(publishedMetricNames(u).contains("yb_node_ysql_connect"));
  }

  @Test
  public void testHealthCheckRecordsCompletionTime() throws Exception {
    Universe u = setupUniverse("univ1");
    setupAlertingData(null, false, false);
    long before = Instant.now().getEpochSecond();

    healthChecker.runHealthCheck(checkParams(u), true).get();

    assertTrue(lastCompletedTime(u).getValue() >= before);
  }

  @Test
  public void testFirstHealthCheckStartsTheClockBeforeItCompletes() throws Exception {
    Universe u = setupUniverse("univ1");
    setupAlertingData(null, false, false);
    AtomicReference<Metric> duringCheck = new AtomicReference<>();
    doAnswer(
            i -> {
              duringCheck.compareAndSet(null, lastCompletedTime(u));
              return null;
            })
        .when(mockNodeUniverseManager)
        .uploadFileToNode(any(NodeUniverseContext.class), any(), any(), any());

    healthChecker.runHealthCheck(checkParams(u), true).get();

    // A check that hangs from here on is reported once this time is old enough.
    assertNotNull(duringCheck.get());
  }

  @Test
  public void testUniverseThatIsNotCheckedHasNoHealthCheckClock() throws Exception {
    Universe u = setupUniverse("univ1");
    Universe.saveDetails(
        u.getUniverseUUID(), univ -> univ.getUniverseDetails().creationSucceeded = false);
    AlertingData alertingData = setupAlertingData(null, false, false);

    healthChecker.checkAllUniverses(defaultCustomer, alertingData, false, false);

    // Started when the check was queued, and dropped when the check skipped the universe.
    long deadline = System.currentTimeMillis() + 30000;
    while (lastCompletedTime(u) != null && System.currentTimeMillis() < deadline) {
      Thread.sleep(50);
    }
    assertNull(lastCompletedTime(u));
  }

  @Test
  public void testRemovedUniverseGetsNoCompletionTime() throws Exception {
    Universe u = setupUniverse("univ1");
    setupAlertingData(null, false, false);
    doAnswer(
            i -> {
              // As RemoveUniverseEntry does while the check runs.
              metricService.delete(MetricFilter.builder().sourceUuid(u.getUniverseUUID()).build());
              Universe.delete(u.getUniverseUUID());
              return null;
            })
        .when(mockNodeUniverseManager)
        .uploadFileToNode(any(NodeUniverseContext.class), any(), any(), any());

    healthChecker.runHealthCheck(checkParams(u), true).get();

    assertNull(lastCompletedTime(u));
  }

  @Test
  public void testScheduleRunnerExportsInterval() {
    healthChecker.scheduleRunner();

    AssertHelper.assertMetricValue(
        metricService,
        MetricKey.builder().name(PlatformMetrics.HEALTH_CHECK_INTERVAL_SEC.getMetricName()).build(),
        300.0);
  }

  @Test
  public void testNodeKeepsScriptsThatReportTheUploadedFingerprint() throws Exception {
    Universe u = setupUniverse("univ1");
    setupAlertingData(null, false, false);
    Map<String, String> fingerprints = recordUploadedFingerprints();
    mockReportWithFingerprint(fingerprints::get);

    healthChecker.runHealthCheck(checkParams(u), true).get();
    healthChecker.runHealthCheck(checkParams(u), true).get();

    verifyNodeUniverseManager(u.getNodes().size() * 2, u.getNodes().size() * 2);
  }

  @Test
  public void testNodeReportingOtherScriptsGetsThemAgain() throws Exception {
    Universe u = setupUniverse("univ1");
    setupAlertingData(null, false, false);
    Map<String, String> fingerprints = recordUploadedFingerprints();
    mockReportWithFingerprint(node -> "other");

    healthChecker.runHealthCheck(checkParams(u), true).get();
    healthChecker.runHealthCheck(checkParams(u), true).get();

    verifyNodeUniverseManager(u.getNodes().size() * 4, u.getNodes().size() * 2);
    assertEquals(u.getNodes().size(), fingerprints.size());
    fingerprints.values().forEach(f -> assertTrue(f.matches("[0-9a-f]{64}")));
  }

  // Records the fingerprint written into the node_health.py last uploaded to each node.
  private Map<String, String> recordUploadedFingerprints() {
    Map<String, String> fingerprints = new ConcurrentHashMap<>();
    Pattern pattern = Pattern.compile("SCRIPT_FINGERPRINT = '([^']*)'");
    doAnswer(
            i -> {
              String target = i.getArgument(2);
              if (target.endsWith("node_health.py")) {
                Matcher m = pattern.matcher(Files.readString(Paths.get((String) i.getArgument(1))));
                assertTrue(m.find());
                fingerprints.put(
                    ((NodeUniverseContext) i.getArgument(0)).getNode().nodeName, m.group(1));
              }
              return null;
            })
        .when(mockNodeUniverseManager)
        .uploadFileToNode(any(NodeUniverseContext.class), any(), any(), any());
    return fingerprints;
  }

  private void mockReportWithFingerprint(Function<String, String> fingerprintByNode) {
    when(mockNodeUniverseManager.runCommand(any(NodeUniverseContext.class), anyList()))
        .thenAnswer(
            i ->
                ShellResponse.create(
                    0,
                    "Command output:\n"
                        + Json.newObject()
                            .put(
                                HealthChecker.SCRIPT_FINGERPRINT_FIELD,
                                fingerprintByNode.apply(
                                    ((NodeUniverseContext) i.getArgument(0)).getNode().nodeName))
                            .set("data", Json.newArray())));
  }

  private HealthChecker.CheckSingleUniverseParams checkParams(Universe u) {
    return new HealthChecker.CheckSingleUniverseParams(
        u, defaultCustomer, true, false, false, null, false /*runImmediately*/);
  }

  private Metric lastCompletedTime(Universe u) {
    return metricService.get(
        MetricKey.builder()
            .customerUuid(defaultCustomer.getUuid())
            .name(PlatformMetrics.HEALTH_CHECK_LAST_COMPLETED_TIME_SEC.getMetricName())
            .sourceUuid(u.getUniverseUUID())
            .build());
  }

  private void runHealthCheck(Universe u) {
    healthChecker.checkSingleUniverse(
        new HealthChecker.CheckSingleUniverseParams(
            u, defaultCustomer, true, false, false, null, false /*runImmediately*/));
  }

  private Set<String> publishedMetricNames(Universe u) {
    return metricService
        .list(MetricFilter.builder().sourceUuid(u.getUniverseUUID()).build())
        .stream()
        .map(Metric::getName)
        .collect(Collectors.toSet());
  }

  // With node_exporter scraping the textfile, only allowlisted checks have their metrics published.
  @Test
  public void testBallastMetricPublishedWhenTextfileCollectorIsUsed() {
    Universe u = setupUniverse("univ1");
    setupAlertingData(null, false, false);
    mockHealthResponseWithNodeMetrics(1);

    runHealthCheck(u);

    assertFalse(publishedMetricNames(u).contains("yb_node_ysql_connect"));
    List<Metric> ballast =
        metricService.list(MetricFilter.builder().sourceUuid(u.getUniverseUUID()).build()).stream()
            .filter(metric -> metric.getName().equals("yb_node_ballast_allocated_bytes"))
            .collect(Collectors.toList());
    assertThat(ballast.size(), equalTo(u.getNodes().size()));
    for (Metric metric : ballast) {
      assertThat(metric.getValue(), equalTo(0D));
      assertThat(metric.getLabelValue("mountpoint"), equalTo("/mnt/d0"));
    }
  }

  @Test
  public void testNodeScriptGetsDataMountPoints() throws Exception {
    Universe u = setupUniverse("univ1");
    Universe.saveDetails(
        u.getUniverseUUID(),
        universe -> {
          DeviceInfo deviceInfo = new DeviceInfo();
          deviceInfo.mountPoints = "/data1,/data2";
          universe.getUniverseDetails().getPrimaryCluster().userIntent.deviceInfo = deviceInfo;
        });
    setupAlertingData(null, false, false);
    List<String> scripts = new CopyOnWriteArrayList<>();
    doAnswer(
            i -> {
              if (i.<String>getArgument(2).endsWith("node_health.py")) {
                scripts.add(Files.readString(Paths.get(i.<String>getArgument(1))));
              }
              return null;
            })
        .when(mockNodeUniverseManager)
        .uploadFileToNode(any(NodeUniverseContext.class), any(), any(), any());

    runHealthCheck(Universe.getOrBadRequest(u.getUniverseUUID()));

    assertFalse(scripts.isEmpty());
    for (String script : scripts) {
      assertTrue(script.contains("\"dataMountPoints\":[\"/data1\",\"/data2\"]"));
    }
  }

  @Test
  public void testDataMountPointParsing() {
    assertEquals(
        List.of("/data1", "/data2"), dataMountPoints(" /data1 , /data2,", 2, CloudType.onprem));
    assertEquals(List.of("/mnt/d0", "/mnt/d1"), dataMountPoints(null, 2, CloudType.aws));
    assertEquals(List.of("/mnt/d0", "/mnt/d1"), dataMountPoints(" ", 2, CloudType.aws));
    assertEquals(List.of(), dataMountPoints("", 2, CloudType.onprem));
    assertEquals(List.of(), dataMountPoints(null, null, CloudType.aws));
  }

  private List<String> dataMountPoints(String mountPoints, Integer numVolumes, CloudType cloud) {
    UserIntent userIntent = new UserIntent();
    userIntent.deviceInfo = new DeviceInfo();
    userIntent.deviceInfo.mountPoints = mountPoints;
    userIntent.deviceInfo.numVolumes = numVolumes;
    return HealthChecker.getDataMountPoints(userIntent, new NodeDetails(), cloud);
  }

  // The "Node exporter" entry reporting node_exporter as not running, first, then a check carrying
  // one node metric.
  private void mockHealthResponseWithNodeMetrics() {
    mockHealthResponseWithNodeMetrics(0);
  }

  // Also carries the "Ballast" entry. The "Node exporter" value is 1 if the textfile collector is
  // in use.
  private void mockHealthResponseWithNodeMetrics(int textfileCollector) {
    when(mockNodeUniverseManager.runCommand(any(NodeUniverseContext.class), anyList()))
        .thenAnswer(
            i -> {
              NodeDetails nodeDetails = ((NodeUniverseContext) i.getArgument(0)).getNode();
              String node =
                  "''node'':''"
                      + nodeDetails.cloudInfo.private_ip
                      + "'', ''node_name'': ''"
                      + nodeDetails.nodeName
                      + "'', ''timestamp_iso'': ''2022-03-01T09:22:23Z'', ''has_warning'': false,"
                      + " ''details'': [], ''has_error'': false, ";
              return ShellResponse.create(
                  0,
                  ("Command output:\n{''error'': false, ''data'': [ {"
                          + node
                          + "''metrics_only'': true, ''message'':''"
                          + NODE_EXPORTER_CHECK_NAME
                          + "'', ''metrics'': [{''name'': ''yb_node_custom_node_metrics'',"
                          + " ''help'': ''h'', ''unit'': ''status'', ''values'': [{''value'': "
                          + textfileCollector
                          + "}]}]"
                          + " }, {"
                          + node
                          + "''metrics_only'': true, ''message'':''Ballast'', ''metrics'':"
                          + " [{''name'': ''yb_node_ballast_allocated_bytes'', ''help'': ''h'',"
                          + " ''unit'': ''bytes'', ''values'': [{''value'': 0, ''labels'':"
                          + " [{''name'': ''mountpoint'', ''value'': ''/mnt/d0''}]}]}]"
                          + " }, {"
                          + node
                          + "''message'':''"
                          + dummyCheck
                          + "'', ''metrics'': [{''name'': ''yb_node_ysql_connect'', ''help'':"
                          + " ''h'', ''unit'': ''status'', ''values'': [{''value'': 1}]}] } ] }")
                      .replace("''", "\""));
            });
  }

  @Test
  public void testCheckSingleUniverse_YbEmail() {
    mockBadHealthResponse();
    Universe u = setupUniverse("univ1");
    setupAlertingData(null, true, false);
    testSingleUniverse(u, YB_ALERT_TEST_EMAIL, false, 1);
  }

  @Test
  public void testCheckSingleUniverse_ReportOnlyErrors() {
    Universe u = setupUniverse("univ1");

    // enable report only errors
    setupAlertingData(null, true, true);
    healthChecker.checkSingleUniverse(
        new HealthChecker.CheckSingleUniverseParams(
            u, defaultCustomer, false, true, false, YB_ALERT_TEST_EMAIL, false /*runImmediately*/));
    verifyNodeUniverseManager(6, 3);

    // Erase stored into DB data to avoid DuplicateKeyException.
    HealthCheck.keepOnlyLast(u.getUniverseUUID(), 0);

    // disable report only errors
    setupAlertingData(null, true, false);
    healthChecker.checkSingleUniverse(
        new HealthChecker.CheckSingleUniverseParams(
            u,
            defaultCustomer,
            false,
            false,
            false,
            YB_ALERT_TEST_EMAIL,
            false /*runImmediately*/));
    verifyNodeUniverseManager(6, 6);
  }

  @Test
  public void testCheckSingleUniverse_CustomEmail() {
    mockBadHealthResponse();
    Universe u = setupUniverse("univ1");
    String email = "foo@yugabyte.com";
    setupAlertingData(email, false, false);
    testSingleUniverse(u, email, false, 1);
  }

  @Test
  public void testCheckSingleUniverse_DisabledAlerts1() {
    mockBadHealthResponse();
    String email = "foo@yugabyte.com";
    Universe u = setupDisabledAlertsConfig(email, 0);
    testSingleUniverse(u, email, false, 1);
  }

  @Test
  public void testCheckSingleUniverse_DisabledAlerts2() {
    mockBadHealthResponse();
    String email = "foo@yugabyte.com";
    Universe u = setupDisabledAlertsConfig(email, Long.MAX_VALUE);
    testSingleUniverse(u, null, false, 1);
  }

  @Test
  public void testCheckSingleUniverse_DisabledAlerts3() {
    mockBadHealthResponse();
    long now = System.currentTimeMillis() / 1000;
    String email = "foo@yugabyte.com";
    Universe u = setupDisabledAlertsConfig(email, now + 1000);
    testSingleUniverse(u, null, false, 1);
  }

  @Test
  public void testCheckSingleUniverse_DisabledAlerts4() {
    mockBadHealthResponse();
    long now = System.currentTimeMillis() / 1000;
    String email = "foo@yugabyte.com";
    Universe u = setupDisabledAlertsConfig(email, now - 10);
    testSingleUniverse(u, email, false, 1);
  }

  @Test
  public void testCheckSingleUniverse_MultipleEmails() {
    mockBadHealthResponse();
    Universe u = setupUniverse("univ1");
    String email = "foo@yugabyte.com";
    setupAlertingData(email, true, false);
    testSingleUniverse(u, String.format("%s,%s", YB_ALERT_TEST_EMAIL, email), false, 1);
  }

  @Test
  public void testCheckSingleUniverse_MultipleUniversesIndividually() {
    mockBadHealthResponse();
    Universe univ1 = setupUniverse("univ1");
    setupAlertingData(null, false, false);
    testSingleUniverse(univ1, null, false, 1);
    Universe univ2 = setupUniverse("univ2");
    testSingleUniverse(univ2, null, false, 2, 12);
  }

  @Test
  public void testCheckAllUniverses_TwoUniverses() {
    Universe u1 = setupUniverse("univ1");
    Universe u2 = setupUniverse("univ2");
    AlertingData alertingData = setupAlertingData(null, false, false);
    healthChecker.checkAllUniverses(defaultCustomer, alertingData, true, false);
    try {
      // Wait for scheduled health checks to run.
      while (!healthChecker.runningHealthChecks.get(u1.getUniverseUUID()).isDone()
          || !healthChecker.runningHealthChecks.get(u2.getUniverseUUID()).isDone()) {}
    } catch (Exception ignored) {
    }
    verifyNodeUniverseManager(12, 6);
  }

  @Test
  public void testScheduleRunner_ChecksAllUniversesAndLoadsCustomerDataOnce() {
    setupUniverse("univ1");
    setupUniverse("univ2");
    setupAlertingData("test@example.com", false, false);
    Customer customerWithoutUniverses = ModelFactory.testCustomer("tc2", "Customer 2");
    when(mockEmailHelper.getDestinations(defaultCustomer.getUuid()))
        .thenReturn(List.of("test@example.com"));

    healthChecker.scheduleRunner();

    // Both universes of the default customer are checked (3 nodes each).
    verifyNodeUniverseManager(12, 6);
    // The destinations are read once for the customer, not once per universe, and not at all for
    // the customer without universes.
    verify(mockEmailHelper, times(1)).getDestinations(defaultCustomer.getUuid());
    verify(mockEmailHelper, never()).getDestinations(customerWithoutUniverses.getUuid());
    // The maintenance windows are listed once per run.
    verify(mockMaintenanceService, times(1)).listActiveWindows();
  }

  @Test
  public void testCheckCustomer_SkipsUniverseWhoseCheckIsStillRunning() {
    Universe u = setupUniverse("univ1");
    CompletableFuture<Void> running = new CompletableFuture<>();
    healthChecker.runningHealthChecks.put(u.getUniverseUUID(), running);

    healthChecker.checkCustomer(defaultCustomer);

    verifyNodeUniverseManager(0, 0);
    assertEquals(running, healthChecker.runningHealthChecks.get(u.getUniverseUUID()));
  }

  @Test
  public void testCheckCustomer_NoUniverse() {
    validateNoDevopsCall();
  }

  @Test
  public void testCheckCustomer_NoAlertingConfig() {
    setupUniverse("univ1");
    healthChecker.checkCustomer(defaultCustomer);
    verifyNodeUniverseManager(6, 3);
  }

  @Test
  public void testCheckCustomer_InvalidUniverseNullDetails() {
    Universe u = setupUniverse("test");
    // Set the details to null.
    Universe.saveDetails(u.getUniverseUUID(), univ -> univ.setUniverseDetails(null));
    setupAlertingData(null, false, false);
    // Add a reference to this on the customer anyway.
    validateNoDevopsCall();
  }

  @Test
  public void testCheckCustomer_UpdateInProgress() {
    Universe u = setupUniverse("test");
    // Set updateInProgress to true.
    Universe.saveDetails(
        u.getUniverseUUID(),
        univ -> {
          UniverseDefinitionTaskParams details = univ.getUniverseDetails();
          details.updateInProgress = true;
          univ.setUniverseDetails(details);
        });
    setupAlertingData(null, false, false);
    healthChecker.checkCustomer(defaultCustomer);
    // Even though the universe is busy (update in progress by a non-backup task), we still refresh
    // the health/metrics scripts on the nodes (6 = 3 nodes x 2 scripts) so they never go stale, but
    // we skip running the health check command itself.
    verifyNodeUniverseManager(6, 0);
  }

  @Test
  @Parameters({
    "BackupTable, true",
    "MultiTableBackup, true",
    "AddNodeToUniverse, false",
    "CreateBackup, true",
    "RestoreBackup, true"
  })
  public void testCheckSingleUniverse_UpdateInProgress(TaskType updatingTask, boolean shouldCheck) {
    Universe u = setupUniverse("test");
    // Set updateInProgress to true.
    u =
        Universe.saveDetails(
            u.getUniverseUUID(),
            univ -> {
              UniverseDefinitionTaskParams details = univ.getUniverseDetails();
              details.updateInProgress = true;
              details.updatingTask = updatingTask;
              univ.setUniverseDetails(details);
            });

    setupAlertingData(null, false, false);
    healthChecker.checkSingleUniverse(
        new HealthChecker.CheckSingleUniverseParams(
            u,
            defaultCustomer,
            false,
            false,
            false,
            YB_ALERT_TEST_EMAIL,
            false /*runImmediately*/));
    // The health/metrics scripts (6 = 3 nodes x 2 scripts) are always refreshed on the nodes, even
    // when the universe is busy with a task, so they never go stale. The health check command
    // (3 = one per node) only runs when the universe is not busy.
    verifyNodeUniverseManager(6, shouldCheck ? 3 : 0);
  }

  @Test
  public void testCheckCustomer_InvalidUniverseBadProvider() {
    Universe u = setupUniverse("test");
    // Setup an invalid provider.
    Universe.saveDetails(
        u.getUniverseUUID(),
        univ -> {
          UniverseDefinitionTaskParams details = univ.getUniverseDetails();
          UniverseDefinitionTaskParams.UserIntent userIntent =
              details.getPrimaryCluster().userIntent;
          TestUtils.existingProviderInitializer(userIntent).setProviderUUID(UUID.randomUUID());
          univ.setUniverseDetails(details);
        });
    setupAlertingData(null, false, false);
    validateNoDevopsCall();
  }

  public void testCheckCustomer_InvalidUniverseNoAccessKey() {
    setupUniverse("test");
    setupAlertingData(null, false, false);
    accessKey.delete();
    validateNoDevopsCall();
  }

  @Test
  public void testTimingLogic() throws MessagingException {
    when(mockEmailHelper.getSmtpData(defaultCustomer.getUuid()))
        .thenReturn(EmailFixtures.createSmtpData());
    when(mockEmailHelper.getDestinations(defaultCustomer.getUuid()))
        .thenReturn(Collections.singletonList(YB_ALERT_TEST_EMAIL));
    setupAlertingData(YB_ALERT_TEST_EMAIL, false, false);
    mockBadHealthResponse();

    // Setup some waits.
    long waitMs = 500;
    // Wait one cycle between checks.
    when(mockConfig.getLong("yb.health.check_interval_ms")).thenReturn(waitMs);
    when(mockConfig.getLong("yb.health.store_interval_ms")).thenReturn(waitMs);
    // Wait two cycles between status updates.
    when(mockConfig.getLong("yb.health.status_interval_ms")).thenReturn(2 * waitMs);

    // Default prep.
    Universe u = setupUniverse("test");

    // First time we both check and send update.
    healthChecker.checkCustomer(defaultCustomer);
    try {
      while (!healthChecker.runningHealthChecks.get(u.getUniverseUUID()).isDone()) {}
    } catch (Exception ignored) {
    }
    verifyNodeUniverseManager(6, 3);
    verify(mockEmailHelper, times(1)).sendEmail(any(), any(), any(), any(), any());

    healthChecker.checkCustomer(defaultCustomer);
    try {
      while (!healthChecker.runningHealthChecks.get(u.getUniverseUUID()).isDone()) {}
    } catch (Exception ignored) {
    }
    verifyNodeUniverseManager(6, 6);
    // Should be onlyMetrics.
    verify(mockEmailHelper, times(1)).sendEmail(any(), any(), any(), any(), any());

    try {
      Thread.sleep(waitMs);
    } catch (InterruptedException e) {
    }
    // One cycle later, we should be running another test, but no status update, so first time
    // running with false.
    healthChecker.checkCustomer(defaultCustomer);
    try {
      while (!healthChecker.runningHealthChecks.get(u.getUniverseUUID()).isDone()) {}
    } catch (Exception ignored) {
    }
    verifyNodeUniverseManager(6, 9);
    verify(mockEmailHelper, times(2)).sendEmail(any(), any(), any(), any(), any());

    // Another cycle later, we should be running yet another test, but now with status update.
    try {
      Thread.sleep(waitMs);
    } catch (InterruptedException e) {
    }
    // One cycle later, we should be running another test, but no status update, so second time
    // running with true.
    healthChecker.checkCustomer(defaultCustomer);
    try {
      while (!healthChecker.runningHealthChecks.get(u.getUniverseUUID()).isDone()) {}
    } catch (Exception ignored) {
    }
    verifyNodeUniverseManager(6, 12);
    verify(mockEmailHelper, times(3)).sendEmail(any(), any(), any(), any(), any());
  }

  @Test
  public void testCheckSingleUniverse_ScriptFailure() {
    ShellResponse dummyShellResponseFail = ShellResponse.create(1, "Should error");

    when(mockNodeUniverseManager.runCommand(any(NodeUniverseContext.class), anyList()))
        .thenReturn(dummyShellResponseFail);
    Universe u = setupUniverse("univ1");
    setupAlertingData(null, false, false);
    testSingleUniverse(u, null, true, 1);
  }

  @Test
  public void testCheckSingleUniverse_YedisEnabled() {
    testSingleUniverseWithYedisState(true);
  }

  @Test
  public void testCheckSingleUniverse_YedisDisabled() {
    testSingleUniverseWithYedisState(false);
  }

  private void testSingleUniverseWithYedisState(boolean enabledYEDIS) {
    Universe u = setupUniverse("univ1");
    UniverseDefinitionTaskParams details = u.getUniverseDetails();
    Cluster cluster = details.clusters.get(0);
    cluster.userIntent.enableYEDIS = enabledYEDIS;

    NodeDetails nd = new NodeDetails();
    nd.isRedisServer = enabledYEDIS;
    nd.redisServerRpcPort = 1234;
    nd.placementUuid = cluster.uuid;
    nd.cloudInfo = new CloudSpecificInfo();
    nd.cloudInfo.private_ip = "1.2.3.4";
    nd.nodeName = "some_node";

    details.nodeDetailsSet.add(nd);
    setupAlertingData(null, true, false);

    healthChecker.checkSingleUniverse(
        new HealthChecker.CheckSingleUniverseParams(
            u, defaultCustomer, true, false, false, null, false /*runImmediately*/));
    ArgumentCaptor<List<String>> expectedCommand = ArgumentCaptor.forClass(List.class);
    verify(mockNodeUniverseManager, times(4))
        .runCommand(any(NodeUniverseContext.class), expectedCommand.capture());

    assertThat(
        expectedCommand.getValue(), equalTo(ImmutableList.of("/home/yugabyte/bin/node_health.py")));
  }

  @Test
  public void testCheckSingleUniverse_YnpVersionCheckEnabled() {
    when(mockConfGetter.getGlobalConf(eq(GlobalConfKeys.enableYnpVersionCheck))).thenReturn(true);
    when(mockConfigHelper.getConfig(ConfigHelper.ConfigType.YugawareMetadata))
        .thenReturn(ImmutableMap.<String, Object>of("ynp_version", "1.2.3"));

    assertThat(
        runSingleUniverseAndCaptureNodeHealthCommand(),
        equalTo(ImmutableList.of("/home/yugabyte/bin/node_health.py", "--yba_ynp_version=1.2.3")));
  }

  @Test
  public void testCheckSingleUniverse_YnpVersionCheckDisabled() {
    when(mockConfGetter.getGlobalConf(eq(GlobalConfKeys.enableYnpVersionCheck))).thenReturn(false);
    when(mockConfigHelper.getConfig(ConfigHelper.ConfigType.YugawareMetadata))
        .thenReturn(ImmutableMap.<String, Object>of("ynp_version", "1.2.3"));

    // Without --yba_ynp_version the node script skips check_ynp_version altogether, so it
    // publishes no yb_node_ynp_version metric and the YNP_VERSION_SKEW alert cannot fire on a
    // missing version file either (PLAT-22229).
    assertThat(
        runSingleUniverseAndCaptureNodeHealthCommand(),
        equalTo(ImmutableList.of("/home/yugabyte/bin/node_health.py")));
  }

  @Test
  public void testCheckSingleUniverse_YnpVersionCheckEnabledWithoutYbaVersion() {
    when(mockConfGetter.getGlobalConf(eq(GlobalConfKeys.enableYnpVersionCheck))).thenReturn(true);
    when(mockConfigHelper.getConfig(ConfigHelper.ConfigType.YugawareMetadata))
        .thenReturn(Collections.emptyMap());

    // YBA cannot determine its own YNP version, so there is nothing to compare against and the
    // check is skipped even though the config is enabled.
    assertThat(
        runSingleUniverseAndCaptureNodeHealthCommand(),
        equalTo(ImmutableList.of("/home/yugabyte/bin/node_health.py")));
  }

  private List<String> runSingleUniverseAndCaptureNodeHealthCommand() {
    Universe u = setupUniverse("univ1");
    setupAlertingData(null, true, false);

    healthChecker.checkSingleUniverse(
        new HealthChecker.CheckSingleUniverseParams(
            u, defaultCustomer, true, false, false, null, false /*runImmediately*/));

    ArgumentCaptor<List<String>> command = ArgumentCaptor.forClass(List.class);
    verify(mockNodeUniverseManager, atLeastOnce())
        .runCommand(any(NodeUniverseContext.class), command.capture());
    return command.getValue();
  }

  @Test
  public void testInvalidUniverseFailureMetric() throws MessagingException {
    Universe u = setupUniverse("test");
    setupAlertingData(YB_ALERT_TEST_EMAIL, false, false);

    // Imitate error while sending the email.
    doThrow(new MessagingException("TestException"))
        .when(mockEmailHelper)
        .sendEmail(any(), any(), any(), any(), any());
    when(mockEmailHelper.getSmtpData(defaultCustomer.getUuid()))
        .thenReturn(EmailFixtures.createSmtpData());

    healthChecker.checkSingleUniverse(
        new HealthChecker.CheckSingleUniverseParams(
            u, defaultCustomer, true, false, false, YB_ALERT_TEST_EMAIL, false /*runImmediately*/));

    verify(mockEmailHelper, times(1)).sendEmail(any(), any(), any(), any(), any());
    // To check that metric is created.
    AssertHelper.assertMetricValue(
        metricService,
        MetricKey.builder()
            .customerUuid(defaultCustomer.getUuid())
            .name(PlatformMetrics.HEALTH_CHECK_NOTIFICATION_STATUS.getMetricName())
            .sourceUuid(u.getUniverseUUID())
            .build(),
        0.0);
  }

  @Test
  public void testCheckSingleUniverse_EmailSentWithTwoContentTypes() throws MessagingException {
    Universe u = setupUniverse("test");
    when(mockEmailHelper.getSmtpData(defaultCustomer.getUuid()))
        .thenReturn(EmailFixtures.createSmtpData());
    healthChecker.checkSingleUniverse(
        new HealthChecker.CheckSingleUniverseParams(
            u, defaultCustomer, true, false, false, YB_ALERT_TEST_EMAIL, false /*runImmediately*/));

    verify(mockEmailHelper, times(1)).sendEmail(any(), any(), any(), any(), any());
    verify(report, times(1)).asHtml(eq(u), any(), anyBoolean());
    verify(report, times(1)).asPlainText(any(), anyBoolean());
  }

  private void mockGoodHealthResponse() {
    when(mockNodeUniverseManager.runCommand(any(NodeUniverseContext.class), anyList()))
        .thenAnswer(
            i -> {
              NodeDetails nodeDetails = ((NodeUniverseContext) i.getArgument(0)).getNode();

              return ShellResponse.create(
                  0,
                  ("Command output:\n{''error'': false, ''data'': [ {''node'':''"
                          + nodeDetails.cloudInfo.private_ip
                          + "'', ''has_error'': false, ''message'':''"
                          + dummyCheck
                          + "'', ''details'': [], ''has_warning'': false, ''node_name'': ''"
                          + nodeDetails.nodeName
                          + "'', ''timestamp_iso'': ''2022-03-01T09:22:23Z'' } ] }")
                      .replace("''", "\""));
            });
  }

  private void mockBadHealthResponse() {
    when(mockNodeUniverseManager.runCommand(any(NodeUniverseContext.class), anyList()))
        .thenAnswer(
            i -> {
              NodeDetails nodeDetails = ((NodeUniverseContext) i.getArgument(0)).getNode();

              return ShellResponse.create(
                  0,
                  "Command output:\n{\"data\":"
                      + "[{\"node\":\""
                      + nodeDetails.cloudInfo.private_ip
                      + "\", \"has_error\": true,"
                      + " \"message\":\""
                      + dummyCheck
                      + "\", \"details\": [\"Some details\"],"
                      + " \"has_warning\": true,"
                      + " \"node_name\": \""
                      + nodeDetails.nodeName
                      + "\","
                      + "\"timestamp_iso\":\"2022-03-01T09:22:23Z\"}]}");
            });
  }

  @Test
  public void testCheckSingleUniverse_EmailSent_RightAlertsResetted() throws MessagingException {
    Universe u = setupUniverse("test");
    when(mockEmailHelper.getSmtpData(defaultCustomer.getUuid()))
        .thenReturn(EmailFixtures.createSmtpData());
    setupAlertingData(YB_ALERT_TEST_EMAIL, false, false);
    mockGoodHealthResponse();

    metricService.setFailureStatusMetric(
        buildMetricTemplate(PlatformMetrics.HEALTH_CHECK_STATUS, u));
    metricService.setFailureStatusMetric(
        buildMetricTemplate(PlatformMetrics.HEALTH_CHECK_NOTIFICATION_STATUS, u));
    metricService.setFailureStatusMetric(
        buildMetricTemplate(PlatformMetrics.ALERT_MANAGER_STATUS, u));

    healthChecker.checkSingleUniverse(
        new HealthChecker.CheckSingleUniverseParams(
            u, defaultCustomer, true, false, false, YB_ALERT_TEST_EMAIL, false /*runImmediately*/));

    AssertHelper.assertMetricValue(
        metricService,
        MetricKey.builder()
            .customerUuid(defaultCustomer.getUuid())
            .name(PlatformMetrics.HEALTH_CHECK_STATUS.getMetricName())
            .sourceUuid(u.getUniverseUUID())
            .build(),
        1.0);

    AssertHelper.assertMetricValue(
        metricService,
        MetricKey.builder()
            .customerUuid(defaultCustomer.getUuid())
            .name(PlatformMetrics.HEALTH_CHECK_NOTIFICATION_STATUS.getMetricName())
            .sourceUuid(u.getUniverseUUID())
            .build(),
        1.0);

    AssertHelper.assertMetricValue(
        metricService,
        MetricKey.builder()
            .customerUuid(defaultCustomer.getUuid())
            .name(PlatformMetrics.ALERT_MANAGER_STATUS.getMetricName())
            .sourceUuid(u.getUniverseUUID())
            .build(),
        0.0);
  }

  @Test
  public void testNodeCheckTimeout() {
    Universe u = setupUniverse("test");
    when(mockEmailHelper.getSmtpData(defaultCustomer.getUuid()))
        .thenReturn(EmailFixtures.createSmtpData());
    setupAlertingData(YB_ALERT_TEST_EMAIL, false, false);

    when(mockNodeUniverseManager.runCommand(any(NodeUniverseContext.class), anyList()))
        .thenReturn(ShellResponse.create(9, StringUtils.EMPTY));
    healthChecker.checkSingleUniverse(
        new HealthChecker.CheckSingleUniverseParams(
            u, defaultCustomer, true, false, false, YB_ALERT_TEST_EMAIL, false /*runImmediately*/));

    HealthCheck results = HealthCheck.getLatest(u.getUniverseUUID());
    assertThat(results, notNullValue());
    assertThat(results.getDetailsJson().getData(), hasSize(3));
    for (NodeData nodeData : results.getDetailsJson().getData()) {

      assertThat(
          nodeData.getDetails(),
          contains(
              "Node check failed: java.lang.RuntimeException:"
                  + " Error occurred. Code: 9. Output: "));
    }
  }

  @Test
  public void testCheckSingleUniverse_WithUnprovisionedNode_AlertSent() {
    Universe u = setupUniverse("univ1");
    UniverseDefinitionTaskParams details = u.getUniverseDetails();
    Cluster cluster = details.clusters.get(0);

    NodeDetails nd = new NodeDetails();
    nd.nodeName = "test";
    nd.redisServerRpcPort = 1234;
    nd.placementUuid = cluster.uuid;
    nd.cloudInfo = new CloudSpecificInfo();

    details.nodeDetailsSet.add(nd);
    setupAlertingData(null, true, false);

    healthChecker.checkSingleUniverse(
        new HealthChecker.CheckSingleUniverseParams(
            u, defaultCustomer, true, false, false, null, false /*runImmediately*/));
    verifyNodeUniverseManager(0, 0);
    AssertHelper.assertMetricValue(
        metricService,
        MetricKey.builder()
            .customerUuid(defaultCustomer.getUuid())
            .name(PlatformMetrics.HEALTH_CHECK_STATUS.getMetricName())
            .sourceUuid(u.getUniverseUUID())
            .build(),
        0.0);
  }

  @Test
  public void testCheckSingleUniverse_WithUnprovisionedNodeNoName_AlertSent() {
    Universe u = setupUniverse("univ1");
    UniverseDefinitionTaskParams details = u.getUniverseDetails();
    Cluster cluster = details.clusters.get(0);

    NodeDetails nd = new NodeDetails();
    nd.redisServerRpcPort = 1234;
    nd.placementUuid = cluster.uuid;
    nd.cloudInfo = new CloudSpecificInfo();

    details.nodeDetailsSet.add(nd);
    setupAlertingData(null, true, false);

    healthChecker.checkSingleUniverse(
        new HealthChecker.CheckSingleUniverseParams(
            u, defaultCustomer, true, false, false, null, false /*runImmediately*/));
    verifyNodeUniverseManager(0, 0);
    AssertHelper.assertMetricValue(
        metricService,
        MetricKey.builder()
            .customerUuid(defaultCustomer.getUuid())
            .name(PlatformMetrics.HEALTH_CHECK_STATUS.getMetricName())
            .sourceUuid(u.getUniverseUUID())
            .build(),
        0.0);
  }

  @Test
  public void testCanHealthCheckUniverse_MissingUniverse() {
    assertFalse(HealthChecker.canHealthCheckUniverse(UUID.randomUUID()));
  }

  @Test
  public void testCanHealthCheckUniverse_ExistingUniverseUnlocked() {
    Universe u = setupUniverse("univ1");
    assertTrue(HealthChecker.canHealthCheckUniverse(u.getUniverseUUID()));
  }

  @Test
  public void testCanHealthCheckUniverse_ExistingUniverseLocked() {
    Universe u = setupUniverse("univ1");
    Universe.saveDetails(
        u.getUniverseUUID(),
        univ -> {
          UniverseDefinitionTaskParams details = univ.getUniverseDetails();
          details.updateInProgress = true;
          univ.setUniverseDetails(details);
        });
    assertFalse(HealthChecker.canHealthCheckUniverse(u.getUniverseUUID()));
  }

  @Test
  public void testCanHealthCheckUniverse_LockedByBackup() {
    Universe u = setupUniverse("univ1");
    Universe.saveDetails(
        u.getUniverseUUID(),
        univ -> {
          UniverseDefinitionTaskParams details = univ.getUniverseDetails();
          details.updateInProgress = true;
          details.updatingTask = TaskType.CreateBackup;
          univ.setUniverseDetails(details);
        });
    assertTrue(HealthChecker.canHealthCheckUniverse(u.getUniverseUUID()));
  }

  @Test
  public void testCanHealthCheckUniverse_LockedByOtherTask() {
    Universe u = setupUniverse("univ1");
    Universe.saveDetails(
        u.getUniverseUUID(),
        univ -> {
          UniverseDefinitionTaskParams details = univ.getUniverseDetails();
          details.updateInProgress = true;
          details.updatingTask = TaskType.EditUniverse;
          univ.setUniverseDetails(details);
        });
    assertFalse(HealthChecker.canHealthCheckUniverse(u.getUniverseUUID()));
  }

  @Test
  public void testCanHealthCheckUniverse_NullDetails() {
    Universe u = setupUniverse("univ1");
    Universe.saveDetails(u.getUniverseUUID(), univ -> univ.setUniverseDetails(null));
    assertFalse(HealthChecker.canHealthCheckUniverse(u.getUniverseUUID()));
  }

  @Test
  public void testCheckSingleUniverse_EmailNotSentIfMetricsOnly() throws MessagingException {
    Universe u = setupUniverse("test");
    when(mockEmailHelper.getSmtpData(defaultCustomer.getUuid()))
        .thenReturn(EmailFixtures.createSmtpData());
    healthChecker.checkSingleUniverse(
        new HealthChecker.CheckSingleUniverseParams(
            u, defaultCustomer, true, false, true, YB_ALERT_TEST_EMAIL, false /*runImmediately*/));

    verify(mockEmailHelper, times(0)).sendEmail(any(), any(), any(), any(), any());
  }

  private HealthCheckOutput successfulNodeAgentHealthCheckOutput() {
    return HealthCheckOutput.newBuilder()
        .setReportJson("{\"data\":[]}")
        .setStartEpochSecs(1L)
        .setEndEpochSecs(2L)
        .build();
  }

  private void enableNodeAgentHealthChecker(long checkIntervalMs) {
    when(mockConfGetter.getGlobalConf(eq(GlobalConfKeys.nodeAgentHealthCheckerDisabled)))
        .thenReturn(false);
    when(mockConfig.getLong("yb.health.check_interval_ms")).thenReturn(checkIntervalMs);
    // Rebuild so healthCheckIntervalMs() re-reads the mock (value is cached after initialize).
    recreateHealthChecker();
    when(mockConfGetter.getConfForScope(
            any(Universe.class), eq(UniverseConfKeys.ddlAtomicityCheckEnabled)))
        .thenReturn(false);
    NodeAgent nodeAgent = mock(NodeAgent.class);
    when(mockNodeAgentClient.getAndUpgradeOrThrow(anyString())).thenReturn(nodeAgent);
    when(mockNodeAgentClient.runOrGetHealthCheck(any(), any(), anyString(), any()))
        .thenReturn(successfulNodeAgentHealthCheckOutput());
  }

  /** Rebuild HealthChecker so a new check_interval_ms value is not blocked by the cached field. */
  private void recreateHealthChecker() {
    healthChecker =
        new HealthChecker(
            app.injector().instanceOf(Environment.class),
            mockConfig,
            mockPlatformScheduler,
            report,
            mockEmailHelper,
            metricService,
            mockruntimeConfigFactory,
            mockConfGetter,
            null,
            mockNodeUniverseManager,
            executorService,
            executorService,
            executorService,
            executorService,
            mockFileHelperService,
            mockMaintenanceService,
            app.injector().instanceOf(YBClientService.class),
            mockConfigHelper,
            mockNodeAgentClient,
            mock(AeonMetricsExport.class)) {
          @Override
          RuntimeConfig<Model> getRuntimeConfig() {
            return new RuntimeConfig<>(mockRuntimeConfig, (t, e) -> {});
          }
        };
    healthChecker.initialize();
  }

  private List<HealthCheckInput> runNodeAgentHealthCheck(Universe u, boolean runImmediately) {
    setupAlertingData(null, false, false);
    HealthCheck.keepOnlyLast(u.getUniverseUUID(), 0);
    clearInvocations(mockNodeAgentClient);
    when(mockNodeAgentClient.getAndUpgradeOrThrow(anyString())).thenReturn(mock(NodeAgent.class));
    when(mockNodeAgentClient.runOrGetHealthCheck(any(), any(), anyString(), any()))
        .thenReturn(successfulNodeAgentHealthCheckOutput());
    healthChecker.checkSingleUniverse(
        new HealthChecker.CheckSingleUniverseParams(
            u, defaultCustomer, false, false, false, null, runImmediately));
    ArgumentCaptor<HealthCheckInput> inputCaptor = ArgumentCaptor.forClass(HealthCheckInput.class);
    verify(mockNodeAgentClient, times(u.getNodes().size()))
        .runOrGetHealthCheck(any(), inputCaptor.capture(), anyString(), any());
    return inputCaptor.getAllValues();
  }

  @Test
  public void testNodeAgentHealthCheckInputDerivedFromHealthCheckInterval() {
    long checkIntervalMs = Duration.ofMinutes(3).toMillis();
    enableNodeAgentHealthChecker(checkIntervalMs);
    Universe u = setupUniverse("univ-na-config");
    int scheduleSecs = (int) (checkIntervalMs / 1000);
    long beforeFloor = Instant.now().getEpochSecond() - scheduleSecs;
    List<HealthCheckInput> inputs = runNodeAgentHealthCheck(u, false /*runImmediately*/);
    long afterFloor = Instant.now().getEpochSecond() - scheduleSecs;

    assertThat(inputs, hasSize(u.getNodes().size()));
    long sharedFloor = inputs.get(0).getMinResultEpochSecs();
    for (HealthCheckInput input : inputs) {
      assertEquals(scheduleSecs, input.getScheduleIntervalSec());
      // Idle keeps the on-node schedule across one missed YBA poll.
      assertEquals(2 * scheduleSecs, input.getIdleTimeoutSec());
      // Same cycle floor on every node (cycle_start - schedule_interval).
      assertEquals(sharedFloor, input.getMinResultEpochSecs());
      assertTrue(input.getMinResultEpochSecs() >= beforeFloor - 1);
      assertTrue(input.getMinResultEpochSecs() <= afterFloor + 1);
      assertFalse(input.getGenerationId().isEmpty());
    }
  }

  @Test
  public void testNodeAgentHealthCheckInputIncludesYnpVersionWhenEnabled() {
    enableNodeAgentHealthChecker(Duration.ofMinutes(3).toMillis());
    when(mockConfGetter.getGlobalConf(eq(GlobalConfKeys.enableYnpVersionCheck))).thenReturn(true);
    when(mockConfigHelper.getConfig(ConfigHelper.ConfigType.YugawareMetadata))
        .thenReturn(ImmutableMap.<String, Object>of("ynp_version", "1.2.3"));
    Universe u = setupUniverse("univ-na-ynp");
    List<HealthCheckInput> inputs = runNodeAgentHealthCheck(u, false /*runImmediately*/);

    for (HealthCheckInput input : inputs) {
      assertEquals("1.2.3", input.getYbaYnpVersion());
    }
  }

  @Test
  public void testNodeAgentHealthCheckInputOmitsYnpVersionWhenDisabled() {
    enableNodeAgentHealthChecker(Duration.ofMinutes(3).toMillis());
    when(mockConfGetter.getGlobalConf(eq(GlobalConfKeys.enableYnpVersionCheck))).thenReturn(false);
    when(mockConfigHelper.getConfig(ConfigHelper.ConfigType.YugawareMetadata))
        .thenReturn(ImmutableMap.<String, Object>of("ynp_version", "1.2.3"));
    Universe u = setupUniverse("univ-na-ynp-off");
    List<HealthCheckInput> inputs = runNodeAgentHealthCheck(u, false /*runImmediately*/);

    for (HealthCheckInput input : inputs) {
      assertTrue(input.getYbaYnpVersion().isEmpty());
    }
  }

  @Test
  public void testNodeAgentHealthCheckGenerationIdStableAcrossPolls() {
    enableNodeAgentHealthChecker(Duration.ofMinutes(3).toMillis());
    Universe u = setupUniverse("univ-na-stable");

    Set<String> first =
        runNodeAgentHealthCheck(u, false /*runImmediately*/).stream()
            .map(HealthCheckInput::getGenerationId)
            .collect(Collectors.toSet());
    Set<String> second =
        runNodeAgentHealthCheck(u, false /*runImmediately*/).stream()
            .map(HealthCheckInput::getGenerationId)
            .collect(Collectors.toSet());

    assertEquals(first, second);
  }

  @Test
  public void testNodeAgentHealthCheckGenerationIdChangesWithHealthCheckInterval() {
    enableNodeAgentHealthChecker(Duration.ofMinutes(3).toMillis());
    Universe u = setupUniverse("univ-na-reschedule");

    Set<String> first =
        runNodeAgentHealthCheck(u, false /*runImmediately*/).stream()
            .map(HealthCheckInput::getGenerationId)
            .collect(Collectors.toSet());

    enableNodeAgentHealthChecker(Duration.ofMinutes(5).toMillis());
    Set<String> second =
        runNodeAgentHealthCheck(u, false /*runImmediately*/).stream()
            .map(HealthCheckInput::getGenerationId)
            .collect(Collectors.toSet());

    assertTrue(Collections.disjoint(first, second));
  }

  @Test
  public void testNodeAgentHealthCheckGenerationIdChangesWithEachUpload() {
    enableNodeAgentHealthChecker(Duration.ofMinutes(3).toMillis());
    Universe u = setupUniverse("univ-na-reupload");

    Set<String> first =
        runNodeAgentHealthCheck(u, false /*runImmediately*/).stream()
            .map(HealthCheckInput::getGenerationId)
            .collect(Collectors.toSet());

    // The same scripts again, which the agent has to snapshot anew.
    healthChecker.markUniverseForReUpload(u.getUniverseUUID());
    Set<String> second =
        runNodeAgentHealthCheck(u, false /*runImmediately*/).stream()
            .map(HealthCheckInput::getGenerationId)
            .collect(Collectors.toSet());

    assertTrue(Collections.disjoint(first, second));
  }

  @Test
  public void testNodeAgentHealthCheckRunImmediatelyUsesUniqueGenerationIds() {
    enableNodeAgentHealthChecker(Duration.ofMinutes(3).toMillis());
    Universe u = setupUniverse("univ-na-immediate");

    Set<String> first =
        runNodeAgentHealthCheck(u, true /*runImmediately*/).stream()
            .map(HealthCheckInput::getGenerationId)
            .collect(Collectors.toSet());
    Set<String> second =
        runNodeAgentHealthCheck(u, true /*runImmediately*/).stream()
            .map(HealthCheckInput::getGenerationId)
            .collect(Collectors.toSet());

    // Each node gets its own UUID generation for an on-demand run.
    assertEquals(u.getNodes().size(), first.size());
    assertEquals(u.getNodes().size(), second.size());
    assertTrue(Collections.disjoint(first, second));
    // UUID form, not the integer-hash generation used by scheduled polls.
    assertTrue(first.iterator().next().contains("-"));
  }
}
