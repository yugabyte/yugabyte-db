// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.commissioner.tasks;

import static com.yugabyte.yw.common.TestHelper.testDatabase;
import static org.junit.Assert.assertEquals;
import static org.junit.Assert.assertNotNull;
import static org.junit.Assert.assertTrue;
import static org.junit.Assert.fail;
import static org.mockito.ArgumentMatchers.any;
import static org.mockito.ArgumentMatchers.anyBoolean;
import static org.mockito.ArgumentMatchers.anyInt;
import static org.mockito.ArgumentMatchers.anyList;
import static org.mockito.ArgumentMatchers.anyLong;
import static org.mockito.ArgumentMatchers.anyString;
import static org.mockito.ArgumentMatchers.endsWith;
import static org.mockito.ArgumentMatchers.eq;
import static org.mockito.Mockito.lenient;
import static org.mockito.Mockito.mock;
import static org.mockito.Mockito.spy;
import static org.mockito.Mockito.times;
import static org.mockito.Mockito.verify;
import static org.mockito.Mockito.when;
import static play.inject.Bindings.bind;

import com.fasterxml.jackson.databind.ObjectMapper;
import com.fasterxml.jackson.databind.node.ArrayNode;
import com.fasterxml.jackson.databind.node.ObjectNode;
import com.google.common.net.HostAndPort;
import com.typesafe.config.Config;
import com.yugabyte.yw.cloud.CloudAPI;
import com.yugabyte.yw.cloud.PublicCloudConstants.Architecture;
import com.yugabyte.yw.cloud.aws.AWSInitializer;
import com.yugabyte.yw.cloud.azu.AZUClientFactory;
import com.yugabyte.yw.cloud.azu.AZUResourceGroupApiClient;
import com.yugabyte.yw.cloud.gcp.GCPInitializer;
import com.yugabyte.yw.cloud.gcp.GCPProjectApiClient;
import com.yugabyte.yw.cloud.gcp.GCPProjectApiClientFactory;
import com.yugabyte.yw.cloud.oci.OCICloudImpl;
import com.yugabyte.yw.commissioner.BaseTaskDependencies;
import com.yugabyte.yw.commissioner.CallHome;
import com.yugabyte.yw.commissioner.Commissioner;
import com.yugabyte.yw.commissioner.Common;
import com.yugabyte.yw.commissioner.Common.CloudType;
import com.yugabyte.yw.commissioner.DefaultExecutorServiceProvider;
import com.yugabyte.yw.commissioner.ExecutorServiceProvider;
import com.yugabyte.yw.commissioner.TaskExecutor;
import com.yugabyte.yw.commissioner.tasks.local.LocalProviderUniverseTestBase;
import com.yugabyte.yw.commissioner.tasks.params.NodeTaskParams;
import com.yugabyte.yw.commissioner.tasks.subtasks.CheckFollowerLag;
import com.yugabyte.yw.commissioner.tasks.subtasks.CheckLeaderlessTablets;
import com.yugabyte.yw.commissioner.tasks.subtasks.CheckUnderReplicatedTablets;
import com.yugabyte.yw.commissioner.tasks.subtasks.DoCapacityReservation;
import com.yugabyte.yw.common.AccessManager;
import com.yugabyte.yw.common.ApiHelper;
import com.yugabyte.yw.common.CloudQueryHelper;
import com.yugabyte.yw.common.CloudUtilFactory;
import com.yugabyte.yw.common.ConfigHelper;
import com.yugabyte.yw.common.CustomerTaskManager;
import com.yugabyte.yw.common.DnsManager;
import com.yugabyte.yw.common.FileHelperService;
import com.yugabyte.yw.common.ImageBundleUtil;
import com.yugabyte.yw.common.KubernetesManagerFactory;
import com.yugabyte.yw.common.LdapUtil;
import com.yugabyte.yw.common.ModelFactory;
import com.yugabyte.yw.common.NetworkManager;
import com.yugabyte.yw.common.NodeAgentClient;
import com.yugabyte.yw.common.NodeAgentManager;
import com.yugabyte.yw.common.NodeManager;
import com.yugabyte.yw.common.NodeUIApiHelper;
import com.yugabyte.yw.common.NodeUniverseContext;
import com.yugabyte.yw.common.NodeUniverseManager;
import com.yugabyte.yw.common.PlatformExecutorFactory;
import com.yugabyte.yw.common.PlatformGuiceApplicationBaseTest;
import com.yugabyte.yw.common.PrometheusConfigManager;
import com.yugabyte.yw.common.ProviderEditRestrictionManager;
import com.yugabyte.yw.common.ReleaseContainer;
import com.yugabyte.yw.common.ReleaseManager;
import com.yugabyte.yw.common.ReleasesUtils;
import com.yugabyte.yw.common.RestoreManagerYb;
import com.yugabyte.yw.common.ShellKubernetesManager;
import com.yugabyte.yw.common.ShellResponse;
import com.yugabyte.yw.common.SoftwareUpgradeHelper;
import com.yugabyte.yw.common.SwamperHelper;
import com.yugabyte.yw.common.TableManager;
import com.yugabyte.yw.common.TableManagerYb;
import com.yugabyte.yw.common.TestHelper;
import com.yugabyte.yw.common.Util;
import com.yugabyte.yw.common.YcqlQueryExecutor;
import com.yugabyte.yw.common.YsqlQueryExecutor;
import com.yugabyte.yw.common.alerts.AlertConfigurationService;
import com.yugabyte.yw.common.alerts.AlertDefinitionService;
import com.yugabyte.yw.common.alerts.AlertService;
import com.yugabyte.yw.common.audit.AuditService;
import com.yugabyte.yw.common.backuprestore.BackupHelper;
import com.yugabyte.yw.common.backuprestore.ybc.YbcManager;
import com.yugabyte.yw.common.config.RuntimeConfGetter;
import com.yugabyte.yw.common.config.RuntimeConfigFactory;
import com.yugabyte.yw.common.config.UniverseConfKeys;
import com.yugabyte.yw.common.config.impl.SettableRuntimeConfigFactory;
import com.yugabyte.yw.common.gflags.AutoFlagUtil;
import com.yugabyte.yw.common.gflags.GFlagsValidation;
import com.yugabyte.yw.common.kms.EncryptionAtRestManager;
import com.yugabyte.yw.common.kms.services.EncryptionAtRestService;
import com.yugabyte.yw.common.kms.util.EncryptionAtRestUtil;
import com.yugabyte.yw.common.kms.util.KeyProvider;
import com.yugabyte.yw.common.metrics.MetricService;
import com.yugabyte.yw.common.nodeui.DumpEntitiesResponse;
import com.yugabyte.yw.common.nodeui.DumpEntitiesResponse.Replica;
import com.yugabyte.yw.common.nodeui.DumpEntitiesResponse.Tablet;
import com.yugabyte.yw.common.operator.OperatorStatusUpdater;
import com.yugabyte.yw.common.operator.OperatorStatusUpdaterFactory;
import com.yugabyte.yw.common.services.YBClientService;
import com.yugabyte.yw.common.supportbundle.SupportBundleComponent;
import com.yugabyte.yw.common.supportbundle.SupportBundleComponentFactory;
import com.yugabyte.yw.common.utils.CapacityReservationUtil;
import com.yugabyte.yw.controllers.handlers.GFlagsAuditHandler;
import com.yugabyte.yw.forms.ITaskParams;
import com.yugabyte.yw.forms.SoftwareUpgradeParams;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams.Cluster;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams.ClusterType;
import com.yugabyte.yw.metrics.CapacityReservationMetrics;
import com.yugabyte.yw.metrics.MetricQueryHelper;
import com.yugabyte.yw.models.Customer;
import com.yugabyte.yw.models.CustomerTask;
import com.yugabyte.yw.models.CustomerTask.TargetType;
import com.yugabyte.yw.models.KmsConfig;
import com.yugabyte.yw.models.NodeAgent;
import com.yugabyte.yw.models.Provider;
import com.yugabyte.yw.models.ProviderDetails;
import com.yugabyte.yw.models.Region;
import com.yugabyte.yw.models.RuntimeConfigEntry;
import com.yugabyte.yw.models.TaskInfo;
import com.yugabyte.yw.models.TaskInfo.State;
import com.yugabyte.yw.models.TelemetryProvider;
import com.yugabyte.yw.models.Universe;
import com.yugabyte.yw.models.YugawareProperty;
import com.yugabyte.yw.models.helpers.CrossCloudFederationTarget;
import com.yugabyte.yw.models.helpers.DeviceInfo;
import com.yugabyte.yw.models.helpers.KnownAlertLabels;
import com.yugabyte.yw.models.helpers.NodeDetails;
import com.yugabyte.yw.models.helpers.TaskType;
import com.yugabyte.yw.models.helpers.exporters.metrics.MetricsExportConfig;
import com.yugabyte.yw.models.helpers.exporters.metrics.UniverseMetricsExporterConfig;
import com.yugabyte.yw.models.helpers.provider.AWSCloudInfo;
import com.yugabyte.yw.models.helpers.telemetry.DataDogConfig;
import com.yugabyte.yw.models.helpers.telemetry.ProviderType;
import io.prometheus.metrics.core.metrics.Gauge;
import io.prometheus.metrics.core.metrics.Histogram;
import io.prometheus.metrics.model.registry.PrometheusRegistry;
import io.prometheus.metrics.model.snapshots.GaugeSnapshot;
import io.prometheus.metrics.model.snapshots.GaugeSnapshot.GaugeDataPointSnapshot;
import io.prometheus.metrics.model.snapshots.HistogramSnapshot;
import io.prometheus.metrics.model.snapshots.HistogramSnapshot.HistogramDataPointSnapshot;
import io.prometheus.metrics.model.snapshots.Label;
import io.prometheus.metrics.model.snapshots.Labels;
import java.nio.file.Files;
import java.nio.file.Paths;
import java.time.Duration;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.Collection;
import java.util.Collections;
import java.util.HashMap;
import java.util.HashSet;
import java.util.List;
import java.util.Map;
import java.util.Optional;
import java.util.Set;
import java.util.TreeMap;
import java.util.UUID;
import java.util.concurrent.atomic.AtomicReference;
import java.util.function.Function;
import java.util.stream.Collectors;
import kamon.instrumentation.play.GuiceModule;
import lombok.Data;
import lombok.extern.slf4j.Slf4j;
import org.jboss.logging.MDC;
import org.junit.Before;
import org.mockito.ArgumentCaptor;
import org.mockito.ArgumentMatchers;
import org.mockito.Mockito;
import org.pac4j.core.context.session.SessionStore;
import org.pac4j.play.CallbackController;
import org.pac4j.play.store.PlayCacheSessionStore;
import org.slf4j.LoggerFactory;
import org.yb.WireProtocol.AppStatusPB;
import org.yb.WireProtocol.AppStatusPB.ErrorCode;
import org.yb.client.AreNodesSafeToTakeDownResponse;
import org.yb.client.GetMasterClusterConfigResponse;
import org.yb.client.LeaderStepDownResponse;
import org.yb.client.ListLiveTabletServersResponse;
import org.yb.client.ListTabletServersResponse;
import org.yb.client.PromoteAutoFlagsResponse;
import org.yb.client.YBClientApi;
import org.yb.master.CatalogEntityInfo;
import org.yb.master.MasterClusterOuterClass.PromoteAutoFlagsResponsePB;
import org.yb.master.MasterTypes.MasterErrorPB;
import org.yb.util.ServerInfo;
import org.yb.util.TabletServerInfo;
import play.Application;
import play.Environment;
import play.inject.guice.GuiceApplicationBuilder;
import play.libs.Json;

@Slf4j
public abstract class CommissionerBaseTest extends PlatformGuiceApplicationBaseTest {
  protected static final int MAX_RETRY_COUNT = 10000;
  protected static final String ENABLE_CUSTOM_HOOKS_PATH =
      "yb.security.custom_hooks.enable_custom_hooks";
  protected static final String ENABLE_SUDO_PATH = "yb.security.custom_hooks.enable_sudo";

  protected AccessManager mockAccessManager = mock(AccessManager.class);
  protected NetworkManager mockNetworkManager = mock(NetworkManager.class);
  protected Config mockConfig;
  protected ConfigHelper mockConfigHelper = mock(ConfigHelper.class);
  protected AWSInitializer mockAWSInitializer = mock(AWSInitializer.class);
  protected GCPInitializer mockGCPInitializer = mock(GCPInitializer.class);
  protected YBClientService mockYBClient = TestHelper.mockYBClientService();
  protected NodeManager mockNodeManager = mock(NodeManager.class);
  protected DnsManager mockDnsManager = mock(DnsManager.class);
  protected TableManager mockTableManager = mock(TableManager.class);
  protected TableManagerYb mockTableManagerYb = mock(TableManagerYb.class);
  protected CloudQueryHelper mockCloudQueryHelper = mock(CloudQueryHelper.class);
  protected ShellKubernetesManager mockKubernetesManager = mock(ShellKubernetesManager.class);
  protected KubernetesManagerFactory mockKubernetesManagerFactory =
      mock(KubernetesManagerFactory.class);
  protected SwamperHelper mockSwamperHelper = mock(SwamperHelper.class);
  protected CallHome mockCallHome = mock(CallHome.class);
  protected CallbackController mockCallbackController = mock(CallbackController.class);
  protected PlayCacheSessionStore mockSessionStore = mock(PlayCacheSessionStore.class);
  protected ApiHelper mockApiHelper = mock(ApiHelper.class);
  protected NodeUIApiHelper mockNodeUIApiHelper = mock(NodeUIApiHelper.class);
  protected MetricQueryHelper mockMetricQueryHelper = mock(MetricQueryHelper.class);
  protected MetricService metricService = mock(MetricService.class);
  protected AlertService alertService = mock(AlertService.class);
  protected AlertDefinitionService alertDefinitionService = mock(AlertDefinitionService.class);
  protected AlertConfigurationService alertConfigurationService =
      mock(AlertConfigurationService.class);
  protected YcqlQueryExecutor mockYcqlQueryExecutor = mock(YcqlQueryExecutor.class);
  protected YsqlQueryExecutor mockYsqlQueryExecutor = mock(YsqlQueryExecutor.class);
  protected LdapUtil mockLdapUtil = mock(LdapUtil.class);
  protected NodeUniverseManager mockNodeUniverseManager = mock(NodeUniverseManager.class);
  protected TaskExecutor taskExecutor = mock(TaskExecutor.class);
  protected EncryptionAtRestManager mockEARManager = mock(EncryptionAtRestManager.class);
  protected SupportBundleComponent mockSupportBundleComponent = mock(SupportBundleComponent.class);
  protected SupportBundleComponentFactory mockSupportBundleComponentFactory =
      mock(SupportBundleComponentFactory.class);
  protected ReleaseManager mockReleaseManager = mock(ReleaseManager.class);
  protected GFlagsValidation mockGFlagsValidation = mock(GFlagsValidation.class);
  protected AutoFlagUtil mockAutoFlagUtil = mock(AutoFlagUtil.class);
  protected ProviderEditRestrictionManager providerEditRestrictionManager =
      mock(ProviderEditRestrictionManager.class);
  protected BackupHelper mockBackupHelper = mock(BackupHelper.class);
  protected PrometheusConfigManager mockPrometheusConfigManager =
      mock(PrometheusConfigManager.class);
  protected YbcManager mockYbcManager = mock(YbcManager.class);
  protected OperatorStatusUpdaterFactory mockOperatorStatusUpdaterFactory =
      mock(OperatorStatusUpdaterFactory.class);
  protected OperatorStatusUpdater mockOperatorStatusUpdater = mock(OperatorStatusUpdater.class);
  protected CloudUtilFactory mockCloudUtilFactory = mock(CloudUtilFactory.class);
  protected ReleasesUtils mockReleasesUtils = mock(ReleasesUtils.class);
  protected NodeAgentManager mockNodeAgentManager = mock(NodeAgentManager.class);
  protected NodeAgentClient mockNodeAgentClient = mock(NodeAgentClient.class);
  protected SoftwareUpgradeHelper mockSoftwareUpgradeHelper = mock(SoftwareUpgradeHelper.class);
  protected GFlagsAuditHandler mockGFlagsAuditHandler = mock(GFlagsAuditHandler.class);
  protected RestoreManagerYb restoreManagerYb = mock(RestoreManagerYb.class);
  protected FileHelperService mockFileHelperService = mock(FileHelperService.class);

  protected BaseTaskDependencies mockBaseTaskDependencies =
      Mockito.mock(BaseTaskDependencies.class);

  protected Customer defaultCustomer;
  protected Provider defaultProvider;
  protected Provider gcpProvider;
  protected Provider azuProvider;
  protected Provider onPremProvider;
  protected Provider kubernetesProvider;
  protected SettableRuntimeConfigFactory factory;
  protected RuntimeConfGetter confGetter;
  protected CloudAPI.Factory mockCloudAPIFactory = mock(CloudAPI.Factory.class);

  protected Commissioner commissioner;
  protected CustomerTaskManager customerTaskManager;
  protected ReleaseManager.ReleaseMetadata releaseMetadata;
  protected ReleaseManager.ReleaseMetadata ybcReleaseMetadata;
  protected ReleaseContainer releaseContainer;
  protected ImageBundleUtil imageBundleUtil;
  protected AZUClientFactory azuClientFactory = mock(AZUClientFactory.class);
  protected AZUResourceGroupApiClient azuResourceGroupApiClient =
      mock(AZUResourceGroupApiClient.class);
  protected GCPProjectApiClientFactory gcpClientFactory = mock(GCPProjectApiClientFactory.class);
  protected GCPProjectApiClient gcpProjectApiClient = mock(GCPProjectApiClient.class);

  protected CloudAPI cloudAPI = mock(CloudAPI.class);
  protected OCICloudImpl mockOCICloudImpl = mock(OCICloudImpl.class);

  protected int failsOnCapacityReservation = 0;
  protected Gauge capacityReservationGauge;
  protected Histogram capacityReservationHistogram;
  protected CapacityReservationMetrics reservationMetrics =
      Mockito.mock(CapacityReservationMetrics.class);

  /** An upgraded node-agent, as the OTEL install payload requires. */
  protected static NodeAgent upgradedNodeAgent(String ip) {
    NodeAgent nodeAgent = new NodeAgent();
    nodeAgent.setUuid(UUID.randomUUID());
    nodeAgent.setIp(ip);
    nodeAgent.setVersion(Util.getYbaVersion());
    return nodeAgent;
  }

  /** Gives defaultProvider (AWS) a GCS federation target and marks the universe configured. */
  protected Universe enableFederatedIam(Universe universe) {
    if (defaultProvider.getDetails().getCloudInfo() == null) {
      defaultProvider.getDetails().setCloudInfo(new ProviderDetails.CloudInfo());
    }
    if (defaultProvider.getDetails().getCloudInfo().aws == null) {
      defaultProvider.getDetails().getCloudInfo().aws = new AWSCloudInfo();
    }
    defaultProvider.getDetails().getCloudInfo().aws.enableFederatedIam = true;
    defaultProvider.getDetails().getCloudInfo().aws.crossCloudFederationTargets =
        Collections.singletonList(
            CrossCloudFederationTarget.of(
                CloudType.gcp,
                "//iam.googleapis.com/projects/1/locations/global/workloadIdentityPools/p"
                    + "/providers/aws",
                null));
    defaultProvider.save();
    return Universe.saveDetails(
        universe.getUniverseUUID(),
        u -> u.getUniverseDetails().getPrimaryCluster().userIntent.setFederationConfigured(true));
  }

  /** The sorted names of the nodes a task ran ManageCloudFederation on. */
  protected static List<String> federatedNodeNames(TaskInfo taskInfo) {
    return taskInfo.getSubTasks().stream()
        .filter(t -> t.getTaskType() == TaskType.ManageCloudFederation)
        .map(t -> t.getTaskParams().get("nodeName").asText())
        .sorted()
        .collect(Collectors.toList());
  }

  protected static List<String> sortedNodeNames(Collection<NodeDetails> nodes) {
    return nodes.stream().map(n -> n.nodeName).sorted().collect(Collectors.toList());
  }

  @Before
  public void setUpBase() {
    UUID yugawareUuid = UUID.randomUUID();
    ObjectNode ywMetadata = Json.newObject();
    ywMetadata.put("yugaware_uuid", yugawareUuid.toString());
    ywMetadata.put("version", "2024.2.0.0-b1");
    YugawareProperty.addConfigProperty(
        ConfigHelper.ConfigType.YugawareMetadata.name(), ywMetadata, "Yugaware Metadata");

    lenient().when(mockConfigHelper.getYugawareUUID()).thenReturn(yugawareUuid);

    mockYsqlQueryExecutor = app.injector().instanceOf(YsqlQueryExecutor.class);
    YsqlQueryExecutor.ConsistencyInfoResp consistencyInfo =
        new YsqlQueryExecutor.ConsistencyInfoResp();
    try {
      java.lang.reflect.Field ywUuidField =
          YsqlQueryExecutor.ConsistencyInfoResp.class.getDeclaredField("ywUuid");
      ywUuidField.setAccessible(true);
      ywUuidField.set(consistencyInfo, yugawareUuid);
    } catch (Exception e) {
      throw new RuntimeException("Failed to set yw_uuid in consistency info", e);
    }
    lenient().when(mockYsqlQueryExecutor.getConsistencyInfo(any())).thenReturn(consistencyInfo);

    mockConfig = spy(app.config());
    commissioner = app.injector().instanceOf(Commissioner.class);
    customerTaskManager = app.injector().instanceOf(CustomerTaskManager.class);
    defaultCustomer = ModelFactory.testCustomer();
    defaultProvider = ModelFactory.awsProvider(defaultCustomer);
    gcpProvider = ModelFactory.gcpProvider(defaultCustomer);
    azuProvider = ModelFactory.azuProvider(defaultCustomer);
    onPremProvider = ModelFactory.onpremProvider(defaultCustomer);
    kubernetesProvider = ModelFactory.kubernetesProvider(defaultCustomer);
    metricService = app.injector().instanceOf(MetricService.class);
    alertService = app.injector().instanceOf(AlertService.class);
    alertDefinitionService = app.injector().instanceOf(AlertDefinitionService.class);
    RuntimeConfigFactory configFactory = app.injector().instanceOf(RuntimeConfigFactory.class);
    alertConfigurationService = spy(app.injector().instanceOf(AlertConfigurationService.class));
    taskExecutor = app.injector().instanceOf(TaskExecutor.class);
    taskExecutor.setMaxWaitForTime(Duration.ofMillis(5));
    providerEditRestrictionManager =
        app.injector().instanceOf(ProviderEditRestrictionManager.class);
    imageBundleUtil = app.injector().instanceOf(ImageBundleUtil.class);
    lenient().when(azuClientFactory.getClient(any())).thenReturn(azuResourceGroupApiClient);
    lenient().when(mockCloudAPIFactory.get(any())).thenReturn(cloudAPI);
    lenient().when(gcpClientFactory.getClient(any())).thenReturn(gcpProjectApiClient);

    // GCP createCapacityReservation: echo back the reservation name (arg 0),
    // matching the AWS/Azure stub style.
    Map<String, Integer> gcpFailsPerReservation = new HashMap<>();
    try {
      lenient()
          .doAnswer(
              invocation -> {
                String reservationName = invocation.getArgument(0);
                if (failsOnCapacityReservation > 0) {
                  int n = gcpFailsPerReservation.merge(reservationName, 1, Integer::sum);
                  if (n <= failsOnCapacityReservation) {
                    throw new RuntimeException("Failing");
                  }
                }
                return reservationName;
              })
          .when(gcpProjectApiClient)
          .createCapacityReservation(
              anyString(), anyString(), anyString(), any(Integer.class), any(Map.class));
    } catch (java.io.IOException e) {
      throw new RuntimeException(e);
    }

    PrometheusRegistry collectorRegistry = new PrometheusRegistry();
    capacityReservationGauge = CapacityReservationMetrics.initReservationGauge(collectorRegistry);
    capacityReservationHistogram =
        CapacityReservationMetrics.initReservationTimeHistogram(collectorRegistry);
    lenient().when(reservationMetrics.getReservationGauge()).thenReturn(capacityReservationGauge);
    lenient()
        .when(reservationMetrics.getReservationTimeHistogram())
        .thenReturn(capacityReservationHistogram);
    lenient()
        .when(reservationMetrics.wrapWithMetrics(any(), anyInt(), any(), any(), any()))
        .thenCallRealMethod();

    // Enable custom hooks in tests
    factory = app.injector().instanceOf(SettableRuntimeConfigFactory.class);
    confGetter = app.injector().instanceOf(RuntimeConfGetter.class);
    factory.globalRuntimeConf().setValue(ENABLE_CUSTOM_HOOKS_PATH, "true");
    factory.globalRuntimeConf().setValue(ENABLE_SUDO_PATH, "true");
    factory.globalRuntimeConf().setValue("yb.universe.consistency_check_enabled", "true");

    when(mockBaseTaskDependencies.getApplication()).thenReturn(app);
    when(mockBaseTaskDependencies.getConfig()).thenReturn(mockConfig);
    when(mockBaseTaskDependencies.getConfigHelper()).thenReturn(mockConfigHelper);
    when(mockBaseTaskDependencies.getEnvironment())
        .thenReturn(app.injector().instanceOf(Environment.class));
    when(mockBaseTaskDependencies.getYbService()).thenReturn(mockYBClient);
    when(mockBaseTaskDependencies.getTableManager()).thenReturn(mockTableManager);
    when(mockBaseTaskDependencies.getTableManagerYb()).thenReturn(mockTableManagerYb);
    when(mockBaseTaskDependencies.getMetricService()).thenReturn(metricService);
    when(mockBaseTaskDependencies.getRuntimeConfigFactory()).thenReturn(configFactory);
    when(mockBaseTaskDependencies.getConfGetter()).thenReturn(confGetter);
    when(mockBaseTaskDependencies.getAlertConfigurationService())
        .thenReturn(alertConfigurationService);
    when(mockBaseTaskDependencies.getExecutorFactory())
        .thenReturn(app.injector().instanceOf(PlatformExecutorFactory.class));
    when(mockBaseTaskDependencies.getTaskExecutor()).thenReturn(taskExecutor);
    when(mockBaseTaskDependencies.getHealthChecker()).thenReturn(mockHealthChecker);
    when(mockBaseTaskDependencies.getNodeManager()).thenReturn(mockNodeManager);
    when(mockBaseTaskDependencies.getBackupHelper()).thenReturn(mockBackupHelper);
    when(mockBaseTaskDependencies.getCommissioner()).thenReturn(commissioner);
    when(mockBaseTaskDependencies.getNodeUIApiHelper()).thenReturn(mockNodeUIApiHelper);
    when(mockBaseTaskDependencies.getReleaseManager()).thenReturn(mockReleaseManager);
    when(mockBaseTaskDependencies.getYsqlQueryExecutor()).thenReturn(mockYsqlQueryExecutor);
    when(mockBaseTaskDependencies.getYcqlQueryExecutor()).thenReturn(mockYcqlQueryExecutor);
    when(mockBaseTaskDependencies.getGFlagsValidation()).thenReturn(mockGFlagsValidation);
    when(mockBaseTaskDependencies.getNodeUniverseManager()).thenReturn(mockNodeUniverseManager);
    lenient().when(mockKubernetesManagerFactory.getManager()).thenReturn(mockKubernetesManager);
    when(mockBaseTaskDependencies.getNodeAgentClient()).thenReturn(mockNodeAgentClient);
    lenient()
        .when(mockNodeAgentClient.getAndUpgradeOrThrow(anyString()))
        .thenAnswer(inv -> upgradedNodeAgent(inv.getArgument(0)));
    when(mockBaseTaskDependencies.getImageBundleUtil()).thenReturn(imageBundleUtil);
    when(mockBaseTaskDependencies.getRestoreManagerYb()).thenReturn(restoreManagerYb);
    when(mockBaseTaskDependencies.getAutoFlagUtil()).thenReturn(mockAutoFlagUtil);
    when(mockBaseTaskDependencies.getAuditService()).thenReturn(mock(AuditService.class));
    releaseMetadata =
        ReleaseManager.ReleaseMetadata.create("1.0.0.0-b1").withFilePath("/fakedb-x86_64.tar.gz");
    ybcReleaseMetadata =
        ReleaseManager.ReleaseMetadata.create("1.0.0.0-b1").withFilePath("fakeybc-x86_64.tar.gz");
    releaseContainer =
        new ReleaseContainer(releaseMetadata, mockCloudUtilFactory, mockConfig, mockReleasesUtils);
    lenient().when(mockReleaseManager.getReleaseByVersion(any())).thenReturn(releaseContainer);
    lenient()
        .when(mockReleaseManager.getYbcReleaseByVersion(any(), any(), any()))
        .thenReturn(ybcReleaseMetadata);
    ShellResponse response = ShellResponse.create(0, "Command output: Linux x86_64");
    lenient()
        .when(mockNodeUniverseManager.runCommand(any(NodeUniverseContext.class), anyList()))
        .thenReturn(response);
    lenient()
        .when(
            mockNodeUniverseManager.runCommand(
                any(NodeUniverseContext.class), anyList(), anyBoolean()))
        .thenReturn(response);
    lenient().when(mockNodeAgentManager.getSoftwareVersion()).thenReturn("2.25.1.0-PRE_RELEASE");
    NodeAgentManager.InstallerFiles.InstallerFilesBuilder builder =
        NodeAgentManager.InstallerFiles.builder();
    builder.packagePath(Paths.get("/opt/yugabyte"));
    builder.certDir("/opt/yugabyte/certs");
    lenient()
        .when(mockNodeAgentManager.getInstallerFiles(any(), any()))
        .thenReturn(builder.build());
    lenient()
        .when(mockNodeAgentManager.getNodeAgentPackagePath(any(), any()))
        .thenReturn(Paths.get("/opt/yugabyte"));
    lenient()
        .when(mockFileHelperService.createTempFile(anyString(), anyString()))
        .thenAnswer(
            inv ->
                Files.createTempFile(
                    inv.getArgument(0, String.class), inv.getArgument(1, String.class)));
    lenient().when(mockNodeUniverseManager.getYbHomeDir(any(), any())).thenReturn("/home/yugabyte");
    lenient()
        .doAnswer(
            inv -> {
              Universe universe = (Universe) inv.getArgument(0);
              NodeTaskParams nodeTaskParam = (NodeTaskParams) inv.getArgument(1);
              Cluster cluster = null;
              if (nodeTaskParam.placementUuid != null) {
                cluster =
                    universe.getUniverseDetails().getClusterByUuid(nodeTaskParam.placementUuid);
              }
              if (cluster == null) {
                cluster = universe.getUniverseDetails().getPrimaryCluster();
              }
              return cluster.userIntent;
            })
        .when(mockNodeManager)
        .getUserIntentFromParams(any(Universe.class), any(NodeTaskParams.class));
    lenient()
        .doAnswer(
            inv -> {
              NodeAgent nodeAgent = spy((NodeAgent) inv.getArgument(0));
              nodeAgent.setUuid(UUID.randomUUID());
              nodeAgent.setState(NodeAgent.State.REGISTERING);
              lenient()
                  .doAnswer(
                      inv1 -> {
                        nodeAgent.setState((NodeAgent.State) inv1.getArgument(0));
                        return nodeAgent;
                      })
                  .when(nodeAgent)
                  .saveState(any());
              lenient()
                  .doAnswer(
                      inv1 -> {
                        NodeAgent.DeployContext ctx = inv1.getArgument(0);
                        nodeAgent.setState(NodeAgent.State.REGISTERED);
                        nodeAgent.setCertificateUuid(ctx.getCertificateUuid());
                        return null;
                      })
                  .when(nodeAgent)
                  .finalizeRegistration(any());
              return nodeAgent;
            })
        .when(mockNodeAgentManager)
        .create(any(), any(), anyBoolean());
    Map<String, Set<String>> reservationsByGroup = new HashMap<>();
    lenient()
        .when(
            azuResourceGroupApiClient.createCapacityReservationGroup(
                anyString(), anyString(), any(Set.class), any(Map.class)))
        .thenAnswer(
            invocation -> {
              String groupName = invocation.getArgument(0);
              reservationsByGroup.put(groupName, new HashSet<>());
              return groupName;
            });
    Map<String, Integer> failsPerReservation = new HashMap<>();
    lenient()
        .when(
            azuResourceGroupApiClient.createCapacityReservation(
                anyString(),
                anyString(),
                anyString(),
                anyString(),
                anyString(),
                any(Integer.class),
                any(Map.class)))
        .thenAnswer(
            invocation -> {
              String groupName = invocation.getArgument(0);
              String reservationName = invocation.getArgument(3);
              if (failsOnCapacityReservation > 0) {
                Integer res = failsPerReservation.merge(reservationName, 1, Integer::sum);
                if (res <= failsOnCapacityReservation) {
                  throw new RuntimeException("Failing");
                }
              }
              reservationsByGroup
                  .computeIfAbsent(groupName, x -> new HashSet<>())
                  .add(reservationName);
              return reservationName;
            });
    lenient()
        .when(azuResourceGroupApiClient.listCapacityReservationGroups())
        .thenAnswer(invocation -> reservationsByGroup.keySet());
    lenient()
        .when(azuResourceGroupApiClient.listCapacityReservations(anyString()))
        .thenAnswer(
            invocation ->
                reservationsByGroup.getOrDefault(invocation.getArgument(0), new HashSet<>()));
    lenient()
        .when(
            cloudAPI.createCapacityReservation(
                any(),
                anyString(),
                anyString(),
                anyString(),
                anyString(),
                any(Integer.class),
                any()))
        .thenAnswer(
            invocation -> {
              String reservationName = invocation.getArgument(1);
              return reservationName;
            });
    lenient().when(cloudAPI.isValidCreds(any())).thenReturn(true);
  }

  // The application wiring below is identical for every test method (a fixed set of mock bindings
  // held in instance fields), so share one application instance across all of the class' methods.
  // Per-method isolation is restored by the base class (DB truncation + mock reset). Subclasses
  // that
  // need genuinely per-method wiring must override this to return false.
  @Override
  protected boolean reusableApplication() {
    return true;
  }

  @Override
  protected Application provideApplication() {
    return configureApplication(
            new GuiceApplicationBuilder()
                .disable(GuiceModule.class)
                .configure(testDatabase())
                .overrides(bind(AccessManager.class).toInstance(mockAccessManager))
                .overrides(bind(NetworkManager.class).toInstance(mockNetworkManager))
                .overrides(bind(ConfigHelper.class).toInstance(mockConfigHelper))
                .overrides(bind(AWSInitializer.class).toInstance(mockAWSInitializer))
                .overrides(bind(GCPInitializer.class).toInstance(mockGCPInitializer))
                .overrides(bind(YBClientService.class).toInstance(mockYBClient))
                .overrides(bind(NodeManager.class).toInstance(mockNodeManager))
                .overrides(bind(DnsManager.class).toInstance(mockDnsManager))
                .overrides(bind(CloudQueryHelper.class).toInstance(mockCloudQueryHelper))
                .overrides(bind(TableManager.class).toInstance(mockTableManager))
                .overrides(bind(TableManagerYb.class).toInstance(mockTableManagerYb))
                .overrides(bind(ShellKubernetesManager.class).toInstance(mockKubernetesManager))
                .overrides(bind(SwamperHelper.class).toInstance(mockSwamperHelper))
                .overrides(bind(CallHome.class).toInstance(mockCallHome))
                .overrides(bind(CallbackController.class).toInstance(mockCallbackController))
                .overrides(bind(SessionStore.class).toInstance(mockSessionStore))
                .overrides(bind(ApiHelper.class).toInstance(mockApiHelper))
                .overrides(bind(MetricQueryHelper.class).toInstance(mockMetricQueryHelper))
                .overrides(bind(BaseTaskDependencies.class).toInstance(mockBaseTaskDependencies))
                .overrides(
                    bind(SupportBundleComponent.class).toInstance(mockSupportBundleComponent))
                .overrides(
                    bind(SupportBundleComponentFactory.class)
                        .toInstance(mockSupportBundleComponentFactory))
                .overrides(bind(YcqlQueryExecutor.class).toInstance(mockYcqlQueryExecutor))
                .overrides(bind(YsqlQueryExecutor.class).toInstance(mockYsqlQueryExecutor))
                .overrides(bind(LdapUtil.class).toInstance(mockLdapUtil))
                .overrides(bind(NodeUniverseManager.class).toInstance(mockNodeUniverseManager))
                .overrides(
                    bind(ExecutorServiceProvider.class).to(DefaultExecutorServiceProvider.class))
                .overrides(bind(EncryptionAtRestManager.class).toInstance(mockEARManager))
                .overrides(bind(GFlagsValidation.class).toInstance(mockGFlagsValidation))
                .overrides(bind(AutoFlagUtil.class).toInstance(mockAutoFlagUtil))
                .overrides(bind(NodeUIApiHelper.class).toInstance(mockNodeUIApiHelper))
                .overrides(bind(BackupHelper.class).toInstance(mockBackupHelper))
                .overrides(bind(YbcManager.class).toInstance(mockYbcManager))
                .overrides(bind(NodeAgentManager.class).toInstance(mockNodeAgentManager))
                .overrides(bind(NodeAgentClient.class).toInstance(mockNodeAgentClient))
                .overrides(bind(SoftwareUpgradeHelper.class).toInstance(mockSoftwareUpgradeHelper))
                .overrides(bind(GFlagsAuditHandler.class).toInstance(mockGFlagsAuditHandler))
                .overrides(bind(AZUClientFactory.class).toInstance(azuClientFactory))
                .overrides(
                    bind(PrometheusConfigManager.class).toInstance(mockPrometheusConfigManager))
                .overrides(bind(ReleaseManager.class).toInstance(mockReleaseManager))
                .overrides(
                    bind(KubernetesManagerFactory.class).toInstance(mockKubernetesManagerFactory)))
        .overrides(bind(FileHelperService.class).toInstance(mockFileHelperService))
        .overrides(bind(CloudAPI.Factory.class).toInstance(mockCloudAPIFactory))
        .overrides(bind(OCICloudImpl.class).toInstance(mockOCICloudImpl))
        .overrides(bind(GCPProjectApiClientFactory.class).toInstance(gcpClientFactory))
        .overrides(bind(CapacityReservationMetrics.class).toInstance(reservationMetrics))
        .overrides(
            bind(OperatorStatusUpdaterFactory.class).toInstance(mockOperatorStatusUpdaterFactory))
        .build();
  }

  public void mockWaits(YBClientApi mockClient) {
    mockWaits(mockClient, 1);
  }

  public void mockWaits(YBClientApi mockClient, int version) {
    try {
      // PlacementUtil mock.
      CatalogEntityInfo.SysClusterConfigEntryPB.Builder configBuilder =
          CatalogEntityInfo.SysClusterConfigEntryPB.newBuilder().setVersion(version);
      GetMasterClusterConfigResponse gcr =
          new GetMasterClusterConfigResponse(0, "", configBuilder.build(), null);
      when(mockClient.getMasterClusterConfig()).thenReturn(gcr);
    } catch (Exception e) {
      fail(e.getMessage());
    }
  }

  protected TaskType assertTaskType(List<TaskInfo> tasks, TaskType expectedTaskType) {
    TaskType taskType = tasks.get(0).getTaskType();
    assertEquals(expectedTaskType, taskType);
    return taskType;
  }

  protected TaskType assertTaskType(List<TaskInfo> tasks, TaskType expectedTaskType, int position) {
    TaskType taskType = tasks.get(0).getTaskType();
    assertEquals("at position " + position, expectedTaskType, taskType);
    return taskType;
  }

  public TaskInfo waitForTask(UUID taskUUID) throws InterruptedException {
    return waitForTask(taskUUID, 200 /*sleepDurationMs*/);
  }

  public TaskInfo waitForTask(UUID taskUUID, long sleepDurationMs) throws InterruptedException {
    return waitForTask(taskUUID, sleepDurationMs, MAX_RETRY_COUNT);
  }

  public TaskInfo waitForTask(UUID taskUUID, long sleepDurationMs, int maxRetries)
      throws InterruptedException {
    int numRetries = 0;
    TaskInfo taskInfo = null;
    while (numRetries < maxRetries) {
      // Here is a hack to decrease amount of accidental problems for tests using this
      // function:
      // Surrounding the next block with try {} catch {} as sometimes h2 raises NPE
      // inside the get() request. We are not afraid of such exception as the next
      // request will succeeded.
      if (!commissioner.isTaskRunning(taskUUID)) {
        try {
          taskInfo = TaskInfo.getOrBadRequest(taskUUID);
          // Also, ensure task details are set before returning.
          if (TaskInfo.TERMINAL_STATES.contains(taskInfo.getTaskState())
              && taskInfo.getTaskParams() != null) {
            return taskInfo;
          }
        } catch (Exception e) {
          log.error(
              "Error while fetching task info for taskUUID: {} : {}. Retrying...",
              taskUUID,
              e.getMessage());
        }
      }
      Thread.sleep(sleepDurationMs);
      numRetries++;
    }
    Optional<TaskInfo> taskInfoOptional = TaskInfo.maybeGet(taskUUID);
    if (!taskInfoOptional.isPresent()) {
      throw new RuntimeException(
          "WaitFor task exceeded maxRetries and could not fetch TaskInfo for taskUUID: "
              + taskUUID);
    }
    taskInfo = taskInfoOptional.get();
    String runningTasks =
        taskInfo.getSubTasks().stream()
            .filter(t -> t.getTaskState() == State.Running)
            .map(t -> getBriefTaskInfo(t))
            .collect(Collectors.joining(","));
    throw new RuntimeException(
        "WaitFor task exceeded maxRetries! Task state is "
            + taskInfo.getTaskState()
            + ".\n Running subtasks: "
            + runningTasks);
  }

  public static String getBriefTaskInfo(TaskInfo taskInfo) {
    StringBuilder sb = new StringBuilder();
    sb.append(taskInfo.getTaskType());
    if (taskInfo.getTaskParams() != null && taskInfo.getTaskParams().has("nodeName")) {
      sb.append("(");
      sb.append(taskInfo.getTaskParams().get("nodeName").textValue());
      if (taskInfo.getTaskParams().has("serverType")) {
        sb.append(" ").append(taskInfo.getTaskParams().get("serverType").textValue());
      }
      if (taskInfo.getTaskParams().has("state")) {
        sb.append(" ").append(taskInfo.getTaskParams().get("state").textValue());
      }
      if (taskInfo.getTaskParams().has("process")) {
        sb.append(" ").append(taskInfo.getTaskParams().get("process").textValue());
      }
      if (taskInfo.getTaskParams().has("command")) {
        sb.append(" ").append(taskInfo.getTaskParams().get("command").textValue());
      }
      sb.append(")");
    }
    return sb.toString();
  }

  public boolean waitForTaskRunning(UUID taskUUID) throws InterruptedException {
    int numRetries = 0;
    while (numRetries < MAX_RETRY_COUNT) {
      // Here is a hack to decrease amount of accidental problems for tests using this
      // function:
      // Surrounding the next block with try {} catch {} as sometimes h2 raises NPE
      // inside the get() request. We are not afraid of such exception as the next
      // request will succeeded.
      boolean isRunning = commissioner.isTaskRunning(taskUUID);
      if (isRunning) {
        return isRunning;
      }
      TaskInfo taskInfo = TaskInfo.getOrBadRequest(taskUUID);
      if (TaskInfo.TERMINAL_STATES.contains(taskInfo.getTaskState())) {
        return false;
      }
      Thread.sleep(10);
      numRetries++;
    }
    throw new RuntimeException(
        "WaitFor task running exceeded maxRetries! Task state is "
            + TaskInfo.getOrBadRequest(taskUUID).getTaskState());
  }

  public void waitForTaskPaused(UUID taskUuid) throws InterruptedException {
    waitForTaskPaused(taskUuid, commissioner);
  }

  public static void waitForTaskPaused(UUID taskUuid, Commissioner commissioner)
      throws InterruptedException {
    int numRetries = 0;
    while (numRetries < MAX_RETRY_COUNT) {
      if (!commissioner.isTaskRunning(taskUuid)) {
        throw new RuntimeException(String.format("Task %s is not running", taskUuid));
      }
      if (commissioner.isTaskPaused(taskUuid)) {
        return;
      }
      Thread.sleep(100);
      numRetries++;
    }
    throw new RuntimeException(
        "WaitFor task exceeded maxRetries! Task state is "
            + TaskInfo.getOrBadRequest(taskUuid).getTaskState());
  }

  public void setAbortPosition(int abortPosition) {
    MDC.remove(Commissioner.SUBTASK_PAUSE_POSITION_PROPERTY);
    MDC.put(Commissioner.SUBTASK_ABORT_POSITION_PROPERTY, String.valueOf(abortPosition));
  }

  public static void setPausePosition(int pausePosition) {
    MDC.remove(Commissioner.SUBTASK_ABORT_POSITION_PROPERTY);
    MDC.put(Commissioner.SUBTASK_PAUSE_POSITION_PROPERTY, String.valueOf(pausePosition));
  }

  public static void clearAbortOrPausePositions() {
    MDC.remove(Commissioner.SUBTASK_ABORT_POSITION_PROPERTY);
    MDC.remove(Commissioner.SUBTASK_PAUSE_POSITION_PROPERTY);
  }

  /** Position of the first subtask of {@code taskType} created so far by the task. */
  public static int firstSubTaskPosition(UUID taskUuid, TaskType taskType) {
    return TaskInfo.getOrBadRequest(taskUuid).getSubTasks().stream()
        .filter(t -> t.getTaskType() == taskType)
        .mapToInt(TaskInfo::getPosition)
        .min()
        .orElseThrow();
  }

  /** Position of the last subtask of {@code taskType} created so far by the task. */
  public static int lastSubTaskPosition(UUID taskUuid, TaskType taskType) {
    return TaskInfo.getOrBadRequest(taskUuid).getSubTasks().stream()
        .filter(t -> t.getTaskType() == taskType)
        .mapToInt(TaskInfo::getPosition)
        .max()
        .orElseThrow();
  }

  public void verifyTaskRetries(
      Customer customer,
      CustomerTask.TaskType customerTaskType,
      TargetType targetType,
      UUID targetUuid,
      TaskType taskType,
      ITaskParams taskParams) {
    verifyTaskRetries(
        customer, customerTaskType, targetType, targetUuid, taskType, taskParams, true, 1);
  }

  public void verifyTaskRetries(
      Customer customer,
      CustomerTask.TaskType customerTaskType,
      TargetType targetType,
      UUID targetUuid,
      TaskType taskType,
      ITaskParams taskParams,
      boolean checkStrictOrdering) {
    verifyTaskRetries(
        customer,
        customerTaskType,
        targetType,
        targetUuid,
        taskType,
        taskParams,
        checkStrictOrdering,
        1);
  }

  /** This method returns all the subtasks of a task. */
  protected Map<Integer, List<TaskInfo>> getSubtasks(UUID taskUuid) throws Exception {
    // Pause at the beginning to capture the sub-tasks to be executed.
    waitForTaskPaused(taskUuid);
    TaskInfo taskInfo = TaskInfo.getOrBadRequest(taskUuid);
    Optional<Integer> optionalIdx =
        taskInfo.getSubTasks().stream()
            .filter(t -> t.getTaskType() == TaskType.FreezeUniverse)
            .map(TaskInfo::getPosition)
            .findFirst();
    if (optionalIdx.isPresent()) {
      // Resume the task to get past the freeze subtask so that all the sub-tasks are created.
      setPausePosition(optionalIdx.get() + 1);
      commissioner.resumeTask(taskUuid);
      waitForTaskPaused(taskUuid);
      taskInfo.refresh();
    }
    // Fetch the original list of sub-tasks to be executed before any retry.
    Map<Integer, List<TaskInfo>> subtaskMap =
        taskInfo.getSubTasks().stream()
            .collect(
                Collectors.groupingBy(
                    TaskInfo::getPosition, () -> new TreeMap<>(), Collectors.toList()));
    // Verify that it has some subtasks after FreezeUniverse if it is present.
    assertTrue(
        "At least some real subtasks must be present",
        subtaskMap.size() > (optionalIdx.isPresent() ? optionalIdx.get() + 1 : 1));
    return subtaskMap;
  }

  /**
   * This method aborts before every sub-task starting from position 0 and retries to make sure no
   * pending subtasks from the first attempt are skipped on every retry. This mainly verifies that
   * conditional blocks (e.g if isMaster) on an enclosing subtask outcome (e.g isMaster = true) do
   * not skip any sub-tasks.
   */
  public void verifyTaskRetries(
      Customer customer,
      CustomerTask.TaskType customerTaskType,
      TargetType targetType,
      UUID targetUuid,
      TaskType taskType,
      ITaskParams taskParams,
      boolean checkStrictOrdering,
      int abortStep) {
    try {
      // Turning off logs for task retry tests as we're doing 194 retries in this test sometimes,
      // and it spams logs like crazy - which will cause OOMs in Jenkins
      // - as Jenkins caches stdout in memory until test finishes.
      ch.qos.logback.classic.Logger rootLogger =
          (ch.qos.logback.classic.Logger)
              LoggerFactory.getLogger(ch.qos.logback.classic.Logger.ROOT_LOGGER_NAME);
      rootLogger.detachAppender("ASYNCSTDOUT");

      setPausePosition(0);
      UUID taskUuid = commissioner.submit(taskType, taskParams);
      CustomerTask.create(
          customer, targetUuid, taskUuid, targetType, customerTaskType, "fake-name");
      Map<Integer, List<TaskInfo>> expectedSubTaskMap = getSubtasks(taskUuid);
      List<TaskType> expectedSubTaskTypes =
          expectedSubTaskMap.values().stream()
              .map(l -> l.get(0).getTaskType())
              .collect(Collectors.toList());
      int freezeIdx = expectedSubTaskTypes.indexOf(TaskType.FreezeUniverse);
      // Number of sub-tasks to be executed on any run.
      int totalSubTaskCount = expectedSubTaskMap.size();
      int pendingSubTaskCount =
          freezeIdx >= 0 ? totalSubTaskCount - (freezeIdx + 1) : totalSubTaskCount;
      int retryCount = 0;
      while (pendingSubTaskCount > 0) {
        clearAbortOrPausePositions();
        // Abort starts from the first sub-task until there is no more sub-task left.
        int abortPosition = totalSubTaskCount - pendingSubTaskCount;
        if (pendingSubTaskCount > 1) {
          log.info(
              "Abort position at {} in the original subtasks {}",
              expectedSubTaskTypes.size() - pendingSubTaskCount,
              expectedSubTaskMap);
          setAbortPosition(abortPosition);
        }

        // mock db version during upgrade and rollback task to take action on all nodes.
        if (taskType.equals(TaskType.SoftwareUpgradeYB)
            || taskType.equals(TaskType.RollbackUpgrade)) {
          Universe universe = Universe.getOrBadRequest(targetUuid);
          int masterTserverNodesCount =
              universe.getMasters().size() + universe.getTServers().size();
          String oldVersion =
              universe.getUniverseDetails().getPrimaryCluster().userIntent.ybSoftwareVersion;
          if (pendingSubTaskCount <= 1) {
            String version;
            if (taskType.equals(TaskType.SoftwareUpgradeYB)) {
              SoftwareUpgradeParams params = (SoftwareUpgradeParams) taskParams;
              version = params.ybSoftwareVersion;
            } else {
              version = universe.getUniverseDetails().prevYBSoftwareConfig.getSoftwareVersion();
            }
            mockDBServerVersion(version, masterTserverNodesCount);
          } else {
            mockDBServerVersion(oldVersion, masterTserverNodesCount);
          }
        }

        // Resume task will resume and abort it if any abort position is set.
        commissioner.resumeTask(taskUuid);
        // Wait for the task to abort.
        TaskInfo taskInfo = waitForTask(taskUuid);
        if (taskInfo.getTaskState() == State.Failure) {
          throw new IllegalStateException(
              "Task failed " + LocalProviderUniverseTestBase.getAllErrorsStr(taskInfo));
        }
        if (pendingSubTaskCount <= 1) {
          assertEquals(State.Success, taskInfo.getTaskState());
        } else {
          assertEquals(State.Aborted, taskInfo.getTaskState());
          // Before retry, set the pause position to capture the list of subtasks
          // for the next abort in the next iteration.
          setPausePosition(0);
          CustomerTask customerTask =
              customerTaskManager.retryCustomerTask(customer.getUuid(), taskUuid);
          retryCount++;
          // New task UUID for the retry.
          taskUuid = customerTask.getTaskUUID();
          // Get the task and sub-tasks that are to be executed on retry.
          Map<Integer, List<TaskInfo>> retrySubTaskMap = getSubtasks(taskUuid);
          log.info(
              "Validating subtasks for next abort position at {} in the original subtasks {}",
              expectedSubTaskTypes.size() - pendingSubTaskCount + 1,
              expectedSubTaskMap);
          List<TaskType> retryTaskTypes =
              retrySubTaskMap.values().stream()
                  .map(l -> l.get(0).getTaskType())
                  .collect(Collectors.toList());
          // Get the tail-end of the sub-tasks with size equal to the pending sub-task count.
          List<TaskType> expectedTailTaskTypes =
              new ArrayList<>(
                  expectedSubTaskTypes.subList(
                      expectedSubTaskTypes.size() - pendingSubTaskCount,
                      expectedSubTaskTypes.size()));
          // The number of sub-tasks to be executed must be at least the pending sub-tasks as some
          // sub-tasks can be re-executed.
          if (retryTaskTypes.size() < pendingSubTaskCount) {
            throw new RuntimeException(
                String.format(
                    "Some subtasks are skipped on retry %d. At least %d sub-tasks are expected, but"
                        + " only %d are found. Expected(at least): %s, found: %s",
                    retryCount,
                    pendingSubTaskCount,
                    retryTaskTypes.size(),
                    expectedTailTaskTypes,
                    retryTaskTypes));
          }
          List<TaskType> tailTaskTypes =
              new ArrayList<>(
                  retryTaskTypes.subList(
                      retryTaskTypes.size() - pendingSubTaskCount, retryTaskTypes.size()));
          if (!checkStrictOrdering) {
            Collections.sort(expectedTailTaskTypes);
            Collections.sort(tailTaskTypes);
          }
          // The tail sublist of sub-subtasks must be exactly equal.
          if (!expectedTailTaskTypes.equals(tailTaskTypes)) {
            throw new RuntimeException(
                String.format(
                    "Mismatched order detected in subtasks (pending %d/%d) on retry %d. Expected:"
                        + " %s, found: %s",
                    pendingSubTaskCount,
                    expectedSubTaskTypes.size(),
                    retryCount,
                    expectedTailTaskTypes,
                    tailTaskTypes));
          }
          totalSubTaskCount = retryTaskTypes.size();
        }
        pendingSubTaskCount -= abortStep;
      }
    } catch (RuntimeException e) {
      throw e;
    } catch (Exception e) {
      throw new RuntimeException(e);
    } finally {
      clearAbortOrPausePositions();
    }
  }

  protected void checkUniverseNodesStates(UUID universeUUID) {
    Universe universe = Universe.getOrBadRequest(universeUUID);
    for (NodeDetails nodeDetails : universe.getUniverseDetails().nodeDetailsSet) {
      if (nodeDetails.state != NodeDetails.NodeState.Live) {
        throw new RuntimeException(
            "Node " + nodeDetails.nodeName + " is left in non-Live state: " + nodeDetails.state);
      }
    }
  }

  protected void setCheckNodesAreSafeToTakeDown(YBClientApi mockClient) {
    try {
      when(mockClient.areNodesSafeToTakeDown(any(), any(), anyLong()))
          .thenReturn(new AreNodesSafeToTakeDownResponse(null));
    } catch (Exception e) {
      throw new RuntimeException(e);
    }
  }

  /**
   * The multi-AZ Kubernetes test universes prefer only az-2, which holds one master, so a master
   * roll steps the leader down before the az-1 and az-3 masters only. Masters roll in no fixed AZ
   * order, so sequence checks drop the stepdowns (see the overloads below) and this checks them.
   */
  protected static void assertMultiAzMasterStepdowns(Collection<TaskInfo> subTasks) {
    assertEquals(
        Set.of("yb-master-0_az-1", "yb-master-0_az-3"),
        subTasks.stream()
            .filter(t -> t.getTaskType() == TaskType.MasterLeaderStepdown)
            .map(t -> t.getTaskParams().path("nodeName").asText())
            .collect(Collectors.toSet()));
  }

  /** Subtasks by position, renumbered without the MasterLeaderStepdown positions. */
  protected static Map<Integer, List<TaskInfo>> withoutMasterLeaderStepdowns(
      Map<Integer, List<TaskInfo>> subTasksByPosition) {
    Map<Integer, List<TaskInfo>> result = new TreeMap<>();
    new TreeMap<>(subTasksByPosition)
        .values().stream()
            .filter(
                tasks ->
                    tasks.stream().noneMatch(t -> t.getTaskType() == TaskType.MasterLeaderStepdown))
            .forEach(tasks -> result.put(result.size(), tasks));
    return result;
  }

  /** A list aligned by position with sequence, without the MasterLeaderStepdown positions. */
  protected static <T> List<T> withoutMasterLeaderStepdowns(
      List<TaskType> sequence, List<T> aligned) {
    List<T> result = new ArrayList<>();
    for (int i = 0; i < aligned.size(); i++) {
      if (i >= sequence.size() || sequence.get(i) != TaskType.MasterLeaderStepdown) {
        result.add(aligned.get(i));
      }
    }
    return result;
  }

  /**
   * Mocks the master leader of a Kubernetes test universe as {@code leader}, a yb-master-0 pod
   * address. A master leader stepdown moves leadership to another master pod and back again, so a
   * stepdown in a master roll completes.
   */
  protected void setK8sMasterLeaderMock(YBClientApi mockClient, HostAndPort leader) {
    String otherHost =
        leader.getHost().contains("-az-2.")
            ? leader.getHost().replace("-az-2.", "-az-1.")
            : leader.getHost().replace("yb-master-0.", "yb-master-1.");
    HostAndPort other =
        leader.hasPort()
            ? HostAndPort.fromParts(otherHost, leader.getPort())
            : HostAndPort.fromHost(otherHost);
    AtomicReference<HostAndPort> masterLeader = new AtomicReference<>(leader);
    try {
      when(mockClient.getLeaderMasterHostAndPort()).thenAnswer(inv -> masterLeader.get());
      LeaderStepDownResponse stepDownResponse = mock(LeaderStepDownResponse.class);
      lenient()
          .when(mockClient.masterLeaderStepDown())
          .thenAnswer(
              inv -> {
                masterLeader.set(masterLeader.get().equals(leader) ? other : leader);
                return stepDownResponse;
              });
    } catch (Exception e) {
      throw new RuntimeException(e);
    }
  }

  public void setLeaderlessTabletsMock() {
    ObjectMapper mapper = new ObjectMapper();
    ObjectNode resultJson = mapper.createObjectNode();
    resultJson.set(CheckLeaderlessTablets.KEY, mapper.createArrayNode());
    when(mockNodeUIApiHelper.getRequest(endsWith(CheckLeaderlessTablets.URL_SUFFIX)))
        .thenReturn(resultJson);
  }

  public void setFollowerLagMock() {
    ObjectMapper mapper = new ObjectMapper();
    ArrayNode followerLagJson = mapper.createArrayNode();
    when(mockNodeUIApiHelper.getRequest(endsWith(CheckFollowerLag.URL_SUFFIX)))
        .thenReturn(followerLagJson);
  }

  public void setUnderReplicatedTabletsMock() {
    ObjectNode underReplicatedTabletsJson = Json.newObject();
    underReplicatedTabletsJson.put("underreplicated_tablets", Json.newArray());
    lenient()
        .when(mockNodeUIApiHelper.getRequest(endsWith(CheckUnderReplicatedTablets.URL_SUFFIX)))
        .thenReturn(underReplicatedTabletsJson);
  }

  /**
   * Mocks the dump entities endpoint response.
   *
   * @param universe the universe we are getting the dump entities endpoint response from.
   * @param nodeName if specified will add the specified node as a replica. If none is specified,
   *     will set all nodes in universe as a replica.
   * @param hasTablets whether or not the nodes will have tablets assigned.
   */
  public void setDumpEntitiesMock(Universe universe, String nodeName, boolean hasTablets) {
    DumpEntitiesResponse.Table table = new DumpEntitiesResponse.Table();
    table.setTableName("Table");
    table.setTableId("TableId1");
    Tablet tablet = new Tablet();
    tablet.setTabletId("TabletId1");
    tablet.setTableId(table.getTableId());

    Collection<NodeDetails> nodes = new HashSet<>();
    if (nodeName.isEmpty()) {
      nodes = universe.getNodes();
    } else {
      nodes.add(universe.getNode(nodeName));
    }

    List<Replica> replicas = new ArrayList<Replica>();
    tablet.setReplicas(replicas);

    if (hasTablets) {
      for (NodeDetails node : nodes) {
        // Replica replica = tablet.getReplicas() == null ? new Replica() : tablet.getReplicas();
        Replica replica = new Replica();
        replica.setAddr(node.cloudInfo.private_ip + ":" + node.tserverRpcPort);
        replicas.add(replica);
      }
    }

    DumpEntitiesResponse response = new DumpEntitiesResponse();
    response.setTablets(Arrays.asList(tablet));
    response.setTables(Collections.singletonList(table));
    ObjectNode dumpEntitiesJson = (ObjectNode) Json.toJson(response);
    when(mockNodeUIApiHelper.getRequest(endsWith(UniverseTaskBase.DUMP_ENTITIES_URL_SUFFIX)))
        .thenReturn(dumpEntitiesJson);
  }

  public void mockDBServerVersion(String oldVersion, String newVersion, int count) {
    mockDBServerVersion(oldVersion, count, newVersion, count);
  }

  public void mockDBServerVersion(String version, int count) {
    List<Optional<String>> response = new ArrayList<>();
    for (int i = 1; i < count; i++) {
      response.add(Optional.of(version));
    }
    Optional<String>[] resp = response.toArray(new Optional[0]);
    when(mockYBClient.getServerVersion(any(), anyString(), anyInt()))
        .thenReturn(Optional.of(version), resp);
  }

  public void mockDBServerVersion(
      String oldVersion, int oldVersionCount, String newVersion, int newVersionCount) {
    List<Optional<String>> response = new ArrayList<>();
    for (int i = 1; i < oldVersionCount; i++) {
      response.add(Optional.of(oldVersion));
    }
    for (int i = 0; i < newVersionCount; i++) {
      response.add(Optional.of(newVersion));
    }
    Optional<String>[] resp = response.toArray(new Optional[0]);
    when(mockYBClient.getServerVersion(any(), anyString(), anyInt()))
        .thenReturn(Optional.of(oldVersion), resp);
  }

  protected void mockLocaleCheckResponse(NodeUniverseManager mockNodeUniverseManager) {
    List<String> command = new ArrayList<>();
    command.add("locale");
    command.add("-a");
    command.add("|");
    command.add("grep");
    command.add("-E");
    command.add("-q");
    command.add("\"en_US.utf8|en_US.UTF-8\"");
    command.add("&&");
    command.add("echo");
    command.add("\"Locale is present\"");
    command.add("||");
    command.add("echo");
    command.add("\"Locale is not present\"");
    ShellResponse shellResponse2 = new ShellResponse();
    shellResponse2.message = "Command output:\\nLocale is present";
    shellResponse2.code = 0;
    lenient()
        .when(mockNodeUniverseManager.runCommand(any(NodeUniverseContext.class), eq(command)))
        .thenReturn(shellResponse2);
  }

  /**
   * Mocks shell responses for {@code CheckDbNodePortConnectivity} subtasks created by {@code
   * createDbNodePortConnectivityCheckTasksForCreatedNodes} (bash + python3 connect_ex script).
   */
  protected void mockDbNodePortConnectivityResponse(NodeUniverseManager mockNodeUniverseManager) {
    ShellResponse response =
        ShellResponse.create(0, ShellResponse.RUN_COMMAND_OUTPUT_PREFIX + "ok");
    lenient()
        .when(
            mockNodeUniverseManager.runCommand(
                any(NodeUniverseContext.class),
                ArgumentMatchers.<List<String>>argThat(
                    cmd ->
                        cmd != null
                            && !cmd.isEmpty()
                            && "bash".equals(cmd.get(0))
                            && cmd.stream()
                                .anyMatch(arg -> arg != null && arg.contains("python3")))))
        .thenReturn(response);
  }

  protected void mockClockSyncResponse(NodeUniverseManager nodeUniverseManager) {
    ShellResponse chronycPresent =
        ShellResponse.create(0, ShellResponse.RUN_COMMAND_OUTPUT_PREFIX + "/usr/bin/chronyc");
    ShellResponse chronycTracking =
        ShellResponse.create(
            ShellResponse.ERROR_CODE_SUCCESS,
            ShellResponse.RUN_COMMAND_OUTPUT_PREFIX
                + "Reference ID    : A9FEA9FE (metadata.google.internal)\n"
                + "    Stratum         : 3\n"
                + "    Ref time (UTC)  : Mon Jun 12 16:18:24 2023\n"
                + "    System time     : 0.000000003 seconds slow of NTP time\n"
                + "    Last offset     : +0.000019514 seconds\n"
                + "    RMS offset      : 0.000011283 seconds\n"
                + "    Frequency       : 99.154 ppm slow\n"
                + "    Residual freq   : +0.009 ppm\n"
                + "    Skew            : 0.106 ppm\n"
                + "    Root delay      : 0.000162946 seconds\n"
                + "    Root dispersion : 0.000101734 seconds\n"
                + "    Update interval : 32.3 seconds\n"
                + "    Leap status     : Normal");
    // Only chronyc commands. A blanket stub would also answer uname -sm, which SetupYNP parses
    // as the node OS.
    lenient()
        .when(
            nodeUniverseManager.runCommand(
                any(NodeUniverseContext.class),
                ArgumentMatchers.<List<String>>argThat(
                    cmd -> cmd != null && cmd.stream().anyMatch(arg -> "chronyc".equals(arg)))))
        .thenAnswer(
            inv -> {
              List<String> cmd = inv.getArgument(1);
              if (cmd.contains("tracking")) {
                return chronycTracking;
              }
              return chronycPresent;
            });
  }

  /**
   * Reports every tserver node with an IP, in every universe, as registered with the master leader,
   * read when the call is made. For tasks whose heartbeat wait checks nodes that get their IPs
   * during the task.
   */
  protected void mockTabletServersFromUniverses(YBClientApi mockClient) throws Exception {
    ListTabletServersResponse response = mock(ListTabletServersResponse.class);
    lenient()
        .when(response.getTabletServersList())
        .thenAnswer(
            invocation -> {
              List<ServerInfo> servers = new ArrayList<>();
              for (Universe universe : Universe.getAllWithoutResources()) {
                for (NodeDetails node : universe.getTServers()) {
                  servers.add(
                      new ServerInfo(
                          node.getNodeName(),
                          node.cloudInfo.private_ip,
                          node.tserverRpcPort,
                          false,
                          ""));
                }
              }
              return servers;
            });
    lenient()
        .when(response.getTabletServersCount())
        .thenAnswer(invocation -> response.getTabletServersList().size());
    lenient().when(mockClient.listTabletServers()).thenReturn(response);
  }

  protected void setMockLiveTabletServers(YBClientApi mockClient, Universe universe) {
    try {
      List<TabletServerInfo> tabletServerInfoList = new ArrayList<>();

      // Loop through both Primary cluster and RR nodes.
      for (Cluster cluster : universe.getUniverseDetails().clusters) {
        UUID clusterUuid = cluster.uuid;
        Set<NodeDetails> nodesInCluster = new HashSet<>(universe.getNodesByCluster(cluster.uuid));
        for (NodeDetails curNode : nodesInCluster) {
          TabletServerInfo.CloudInfo cloudInfo = new TabletServerInfo.CloudInfo();
          cloudInfo.setCloud(curNode.cloudInfo.cloud);
          cloudInfo.setRegion(curNode.cloudInfo.region);
          cloudInfo.setZone(curNode.cloudInfo.az);

          TabletServerInfo tserverInfo = new TabletServerInfo();
          tserverInfo.setCloudInfo(cloudInfo);
          tserverInfo.setPermanentUuid(UUID.randomUUID().toString().replace("-", ""));
          tserverInfo.setInPrimaryCluster(cluster.clusterType.equals(ClusterType.PRIMARY));
          tserverInfo.setPlacementUuid(clusterUuid);
          tserverInfo.setPrivateRpcAddress(
              HostAndPort.fromParts(curNode.cloudInfo.private_ip, curNode.tserverRpcPort));

          tabletServerInfoList.add(tserverInfo);
        }
      }
      ListLiveTabletServersResponse listLiveTabletServersResponse =
          mock(ListLiveTabletServersResponse.class);
      when(listLiveTabletServersResponse.getTabletServers()).thenReturn(tabletServerInfoList);
      when(mockClient.listLiveTabletServers()).thenReturn(listLiveTabletServersResponse);
    } catch (Exception e) {
      fail(e.getMessage());
    }
  }

  @Data
  protected static class AzureReservationGroup {
    final Region region;
    final Map<String, Map<String, List<String>>> instanceTypeToZonesAndNodes;

    public static AzureReservationGroup of(
        Region region, Map<String, Map<String, List<String>>> mapping) {
      return new AzureReservationGroup(region, mapping);
    }
  }

  protected void verifyCapacityReservationAZU(UUID universeUUID, AzureReservationGroup... groups) {
    List<Double> nodesCounts = new ArrayList<>();

    for (int i = 0; i < groups.length; i++) {
      verifyCapacityReservationAZUPerRegion(
          universeUUID, groups[i].region, groups[i].instanceTypeToZonesAndNodes);
      groups[i].instanceTypeToZonesAndNodes.values().stream()
          .flatMap(x -> x.values().stream())
          .forEach(nodes -> nodesCounts.add((double) nodes.size()));
    }
    validateMetrics(Common.CloudType.azu, nodesCounts, groups.length);
  }

  private void verifyCapacityReservationAZUPerRegion(
      UUID universeUUID,
      Region region,
      Map<String, Map<String, List<String>>> instanceTypeToZonesAndNodes) {
    Universe universe = Universe.getOrBadRequest(universeUUID);
    Provider provider = region.getProvider();
    String regionGroup =
        DoCapacityReservation.getCapacityReservationGroupName(
            universeUUID,
            DoCapacityReservation.getProviderStr(provider, universe),
            region.getCode());

    Set<String> allZones =
        instanceTypeToZonesAndNodes.values().stream()
            .flatMap(zs -> zs.keySet().stream())
            .collect(Collectors.toSet());

    Map<String, String> tags =
        Map.of("universe-name", "universe-test", "universe-uuid", universeUUID.toString());

    verify(azuResourceGroupApiClient)
        .createCapacityReservationGroup(
            Mockito.eq(regionGroup),
            Mockito.eq(region.getCode()),
            Mockito.eq(allZones),
            Mockito.eq(tags));

    instanceTypeToZonesAndNodes.forEach(
        (instanceType, map) -> {
          map.forEach(
              (zone, nodes) -> {
                String instanceTypeRes =
                    DoCapacityReservation.getInstanceReservationName(instanceType, zone);
                verify(azuResourceGroupApiClient)
                    .createCapacityReservation(
                        Mockito.eq(regionGroup),
                        Mockito.eq(region.getCode()),
                        Mockito.eq(zone),
                        Mockito.eq(instanceTypeRes),
                        Mockito.eq(instanceType),
                        Mockito.eq(Integer.valueOf(nodes.size())),
                        Mockito.eq(tags));

                verify(azuResourceGroupApiClient)
                    .deleteCapacityReservation(
                        Mockito.eq(regionGroup),
                        Mockito.eq(instanceTypeRes),
                        Mockito.eq(new HashSet<>(nodes)));
              });
        });

    verify(azuResourceGroupApiClient).deleteCapacityReservationGroup(Mockito.eq(regionGroup));
  }

  private void validateMetrics(Common.CloudType cloudType, List<Double> batches, int groups) {
    List<CapacityReservationUtil.ReservationAction> expectedActions = new ArrayList<>();
    for (int i = 0; i < batches.size(); i++) {
      expectedActions.add(CapacityReservationUtil.ReservationAction.RESERVE);
      expectedActions.add(CapacityReservationUtil.ReservationAction.RELEASE);
    }
    if (cloudType == Common.CloudType.azu) {
      for (int i = 0; i < groups; i++) {
        expectedActions.add(CapacityReservationUtil.ReservationAction.CREATE_GROUP);
        expectedActions.add(CapacityReservationUtil.ReservationAction.DELETE_GROUP);
      }
    }

    Set<CapacityReservationUtil.ReservationAction> expectedActionsSet =
        new HashSet<>(expectedActions);
    List<Double> batchesToRelease = new ArrayList<>(batches);

    GaugeSnapshot capacityReservationGaugeSnapshot =
        (GaugeSnapshot)
            capacityReservationGauge.collect(
                name -> name.equals(CapacityReservationMetrics.RESERVATION));

    log.debug("Expected: {}", expectedActions);
    log.debug("Expected nodes {}", batches);

    for (GaugeDataPointSnapshot dataPoint : capacityReservationGaugeSnapshot.getDataPoints()) {
      log.debug("Getting {}", Json.toJson(dataPoint));
      Map<String, String> lablesMap = toLabelMap(dataPoint.getLabels());
      assertEquals(cloudType.name(), lablesMap.get(KnownAlertLabels.CLOUD_TYPE.labelName()));
      assertEquals("success", lablesMap.get(KnownAlertLabels.OPERATION_STATUS.labelName()));
      CapacityReservationUtil.ReservationAction action =
          CapacityReservationUtil.ReservationAction.valueOf(
              lablesMap.get(KnownAlertLabels.OPERATION_TYPE.labelName()));
      assertTrue(expectedActions.remove(action));
      switch (action) {
        case RESERVE:
          assertTrue(
              "Not found reserve of nodes " + dataPoint.getValue(),
              batches.remove(dataPoint.getValue()));
          break;
        case RELEASE:
          assertTrue(
              "Not found release of nodes " + dataPoint.getValue(),
              batchesToRelease.remove(dataPoint.getValue()));
          break;
        case CREATE_GROUP:
        case DELETE_GROUP:
          assertEquals(1d, dataPoint.getValue(), 0.000000001d);
          break;
      }
    }
    assertEquals(0, expectedActions.size());
    assertEquals(0, batches.size());
    assertEquals(0, batchesToRelease.size());

    HistogramSnapshot timingsGauge =
        (HistogramSnapshot)
            capacityReservationHistogram.collect(
                name -> name.equals(CapacityReservationMetrics.RESERVATION_TIME));

    Set<CapacityReservationUtil.ReservationAction> histogramActions = new HashSet<>();
    for (HistogramDataPointSnapshot dataPoint : timingsGauge.getDataPoints()) {
      Map<String, String> lablesMap = toLabelMap(dataPoint.getLabels());
      assertTrue(lablesMap.containsKey(KnownAlertLabels.CLOUD_TYPE.labelName()));
      assertTrue(lablesMap.containsKey(KnownAlertLabels.OPERATION_STATUS.labelName()));
      histogramActions.add(
          CapacityReservationUtil.ReservationAction.valueOf(
              lablesMap.get(KnownAlertLabels.OPERATION_TYPE.labelName())));
    }
    // Checking that all actions are included.
    assertEquals(expectedActionsSet, histogramActions);
  }

  protected void verifyCapacityReservationAws(
      UUID universeUUID, Map<String, Map<String, ZoneData>>... instanceTypeToZonesAndNodesArray) {
    verifyCapacityReservationAws(universeUUID, defaultProvider, instanceTypeToZonesAndNodesArray);
  }

  protected void verifyCapacityReservationAws(
      UUID universeUUID,
      Provider provider,
      Map<String, Map<String, ZoneData>>... instanceTypeToZonesAndNodesArray) {
    Universe universe = Universe.getOrBadRequest(universeUUID);
    String providerStr = DoCapacityReservation.getProviderStr(provider, universe);

    List<Double> nodesCounts = new ArrayList<>();
    for (Map<String, Map<String, ZoneData>> instanceTypeToZonesAndNodes :
        instanceTypeToZonesAndNodesArray) {
      instanceTypeToZonesAndNodes.forEach(
          (instanceType, map) -> {
            map.forEach(
                (zone, zoneData) -> {
                  String instanceTypeRes =
                      DoCapacityReservation.getZoneInstanceCapacityReservationName(
                          universeUUID, providerStr, "az-" + zone, instanceType);
                  verify(cloudAPI)
                      .createCapacityReservation(
                          Mockito.eq(defaultProvider),
                          Mockito.eq(instanceTypeRes),
                          Mockito.eq(zoneData.region),
                          Mockito.eq("az-" + zone),
                          Mockito.eq(instanceType),
                          Mockito.eq(Integer.valueOf(zoneData.nodes.size())),
                          Mockito.eq(
                              Map.of(
                                  "universe-name",
                                  "universe-test",
                                  "universe-uuid",
                                  universeUUID.toString())));
                  nodesCounts.add((double) zoneData.nodes.size());
                  verify(cloudAPI)
                      .deleteCapacityReservation(
                          Mockito.eq(defaultProvider),
                          Mockito.eq(zoneData.region),
                          Mockito.eq(instanceTypeRes));
                });
          });
    }

    validateMetrics(Common.CloudType.aws, nodesCounts, 0);
  }

  @SafeVarargs
  protected final void verifyCapacityReservationGcp(
      UUID universeUUID, Map<String, Map<String, ZoneData>>... instanceTypeToZonesAndNodesArray)
      throws java.io.IOException {
    verifyCapacityReservationGcp(universeUUID, gcpProvider, instanceTypeToZonesAndNodesArray);
  }

  @SafeVarargs
  protected final void verifyCapacityReservationGcp(
      UUID universeUUID,
      Provider provider,
      Map<String, Map<String, ZoneData>>... instanceTypeToZonesAndNodesArray)
      throws java.io.IOException {
    Universe universe = Universe.getOrBadRequest(universeUUID);

    // Capture all create calls so we can map (instanceType, zone) -> reservationName
    // without relying on persisted CapacityReservationState (which may be cleared
    // by later subtasks in the CreateUniverse pipeline).
    ArgumentCaptor<String> nameCaptor = ArgumentCaptor.forClass(String.class);
    ArgumentCaptor<String> zoneCaptor = ArgumentCaptor.forClass(String.class);
    ArgumentCaptor<String> typeCaptor = ArgumentCaptor.forClass(String.class);
    ArgumentCaptor<Integer> countCaptor = ArgumentCaptor.forClass(Integer.class);
    @SuppressWarnings({"unchecked", "rawtypes"})
    ArgumentCaptor<Map<String, String>> tagsCaptor =
        (ArgumentCaptor<Map<String, String>>) (ArgumentCaptor) ArgumentCaptor.forClass(Map.class);

    verify(gcpProjectApiClient, Mockito.atLeast(0))
        .createCapacityReservation(
            nameCaptor.capture(),
            zoneCaptor.capture(),
            typeCaptor.capture(),
            countCaptor.capture(),
            tagsCaptor.capture());

    // Build (instanceType, zoneCode) -> reservationName index from captured calls.
    Map<String, Map<String, String>> capturedNames = new HashMap<>();
    List<String> capturedNameVals = nameCaptor.getAllValues();
    List<String> capturedZoneVals = zoneCaptor.getAllValues();
    List<String> capturedTypeVals = typeCaptor.getAllValues();
    for (int i = 0; i < capturedNameVals.size(); i++) {
      capturedNames
          .computeIfAbsent(capturedTypeVals.get(i), x -> new HashMap<>())
          .put(capturedZoneVals.get(i), capturedNameVals.get(i));
    }

    List<Double> nodesCounts = new ArrayList<>();
    for (Map<String, Map<String, ZoneData>> instanceTypeToZonesAndNodes :
        instanceTypeToZonesAndNodesArray) {
      for (Map.Entry<String, Map<String, ZoneData>> typeEntry :
          instanceTypeToZonesAndNodes.entrySet()) {
        String instanceType = typeEntry.getKey();
        for (Map.Entry<String, ZoneData> zoneEntry : typeEntry.getValue().entrySet()) {
          String zone = zoneEntry.getKey();
          ZoneData zoneData = zoneEntry.getValue();
          String fullZone = "az-" + zone;

          String reservationName =
              capturedNames.getOrDefault(instanceType, Collections.emptyMap()).get(fullZone);
          assertNotNull(
              "Expected captured GCP reservation for "
                  + instanceType
                  + "/"
                  + fullZone
                  + ". All captured: "
                  + capturedNames,
              reservationName);
          assertTrue(
              "GCP reservation name must start with r-: " + reservationName,
              reservationName.startsWith("r-"));

          Map<String, String> expectedTags =
              Map.of(
                  "universe-name",
                  "universe-test",
                  "universe-uuid",
                  universeUUID.toString(),
                  "zone",
                  fullZone,
                  "instance-type",
                  instanceType);

          verify(gcpProjectApiClient)
              .createCapacityReservation(
                  Mockito.eq(reservationName),
                  Mockito.eq(fullZone),
                  Mockito.eq(instanceType),
                  Mockito.eq(Integer.valueOf(zoneData.nodes.size())),
                  Mockito.eq(expectedTags));
          nodesCounts.add((double) zoneData.nodes.size());
          verify(gcpProjectApiClient)
              .deleteCapacityReservation(
                  Mockito.eq(reservationName), Mockito.eq(fullZone), Mockito.eq(true));
        }
      }
    }

    // validateMetrics(Common.CloudType.gcp, nodesCounts, 0);
  }

  /**
   * Adds the Azure LUN metadata that the devops host-info ("list") command reports for a node. YNP
   * provisioning recovers Azure LUNs from that output (see YNPProvisioning.ensureAzureLunIndexes),
   * so node command stubs have to model it for Azure nodes: the persisted LUNs when present,
   * otherwise one LUN per volume in attachment order. Returns false, leaving the response
   * untouched, when the node is not an Azure node.
   */
  protected boolean addAzureLunIndexes(ObjectNode respJson, NodeTaskParams params) {
    if (params.getUniverseUUID() == null || params.nodeName == null) {
      return false;
    }
    Universe universe = Universe.maybeGet(params.getUniverseUUID()).orElse(null);
    if (universe == null) {
      return false;
    }
    NodeDetails node = universe.getNode(params.nodeName);
    if (node == null) {
      return false;
    }
    Cluster cluster = universe.getUniverseDetails().getClusterByUuid(node.placementUuid);
    if (cluster == null) {
      return false;
    }
    // Resolve the provider per node like YNPProvisioning does: a cluster may mix providers and
    // a read replica intent may not carry providerType.
    Provider provider;
    try {
      provider = Util.getProviderForNode(node, cluster);
    } catch (RuntimeException e) {
      return false;
    }
    if (provider == null || provider.getCloudCode() != Common.CloudType.azu) {
      return false;
    }
    ArrayNode lunIndexes = respJson.putArray("lun_indexes");
    Integer[] persisted = node.cloudInfo == null ? null : node.cloudInfo.lun_indexes;
    if (persisted != null && persisted.length > 0) {
      for (Integer lun : persisted) {
        lunIndexes.add(lun);
      }
      return true;
    }
    DeviceInfo deviceInfo =
        params.deviceInfo != null
            ? params.deviceInfo
            : cluster.userIntent.evaluateDeviceInfoForNode(node);
    int numVolumes =
        deviceInfo != null && deviceInfo.numVolumes != null ? deviceInfo.numVolumes : 1;
    for (int lun = 0; lun < numVolumes; lun++) {
      lunIndexes.add(lun);
    }
    return true;
  }

  protected void verifyNodeInteractionsCapacityReservation(
      int numberOfInvocations,
      NodeManager.NodeCommandType commandType,
      Function<NodeTaskParams, String> capacityExtractor,
      Map<String, List<String>> reservationToNodes) {
    ArgumentCaptor<NodeManager.NodeCommandType> typeArgumentCaptor =
        ArgumentCaptor.forClass(NodeManager.NodeCommandType.class);
    ArgumentCaptor<NodeTaskParams> nodeTaskParamCaptor =
        ArgumentCaptor.forClass(NodeTaskParams.class);

    verify(mockNodeManager, times(numberOfInvocations))
        .nodeCommand(typeArgumentCaptor.capture(), nodeTaskParamCaptor.capture());

    int j = 0;
    List<NodeTaskParams> allParams = nodeTaskParamCaptor.getAllValues();
    for (NodeManager.NodeCommandType allValue : typeArgumentCaptor.getAllValues()) {
      if (allValue == commandType) {
        NodeTaskParams nodeTaskParams = allParams.get(j);
        String reservation = capacityExtractor.apply(nodeTaskParams);
        assertNotNull("Expected reservation in params " + Json.toJson(nodeTaskParams), reservation);
        assertTrue(reservationToNodes.get(reservation).contains(nodeTaskParams.nodeName));
      }
      j++;
    }
  }

  protected class ZoneData {
    public final String region;
    public final List<String> nodes;

    public ZoneData(String region, List<String> nodes) {
      this.region = region;
      this.nodes = nodes;
    }
  }

  // Collector config rewrites run last, just before the universe update is marked successful.
  protected void assertOtelRewritesRunLast(TaskInfo taskInfo) {
    int firstRefresh =
        taskInfo.getSubTasks().stream()
            .filter(t -> t.getTaskType() == TaskType.ManageOtelCollector)
            .mapToInt(TaskInfo::getPosition)
            .min()
            .getAsInt();
    int lastOther =
        taskInfo.getSubTasks().stream()
            .filter(
                t ->
                    t.getTaskType() != TaskType.ManageOtelCollector
                        && t.getTaskType() != TaskType.UniverseUpdateSucceeded)
            .mapToInt(TaskInfo::getPosition)
            .max()
            .getAsInt();
    assertTrue(firstRefresh > lastOther);
  }

  // Saves a DataDog telemetry provider for the default customer.
  protected TelemetryProvider saveDataDogTelemetryProvider() {
    DataDogConfig ddConfig = new DataDogConfig();
    ddConfig.setType(ProviderType.DATA_DOG);
    ddConfig.setSite("datadoghq.com");
    ddConfig.setApiKey("apiKey");
    TelemetryProvider telemetryProvider = new TelemetryProvider();
    telemetryProvider.setUuid(UUID.randomUUID());
    telemetryProvider.setCustomerUUID(defaultCustomer.getUuid());
    telemetryProvider.setName("dd-tp-" + telemetryProvider.getUuid());
    telemetryProvider.setConfig(ddConfig);
    telemetryProvider.setTags(Map.of());
    telemetryProvider.save();
    return telemetryProvider;
  }

  // Turns on metrics export to a DataDog provider, so tasks plan ManageOtelCollector subtasks.
  protected Universe enableMetricsExport(UUID universeUUID) {
    TelemetryProvider telemetryProvider = saveDataDogTelemetryProvider();
    Universe universe =
        Universe.saveDetails(
            universeUUID,
            u -> {
              MetricsExportConfig metricsExportConfig = new MetricsExportConfig();
              UniverseMetricsExporterConfig exporterConfig = new UniverseMetricsExporterConfig();
              exporterConfig.setExporterUuid(telemetryProvider.getUuid());
              metricsExportConfig.setUniverseMetricsExporterConfig(List.of(exporterConfig));
              u.getUniverseDetails().getPrimaryCluster().userIntent.metricsExportConfig =
                  metricsExportConfig;
              u.getUniverseDetails().otelCollectorEnabled = true;
              // ManageOtelCollector builds its install payload from the universe architecture.
              u.getUniverseDetails().arch = Architecture.x86_64;
            });
    // With an architecture set, the precheck looks for a local release package the test lacks.
    RuntimeConfigEntry.upsert(universe, UniverseConfKeys.validateLocalRelease.getKey(), "false");
    return universe;
  }

  Map<String, String> toLabelMap(Labels labels) {
    return labels.stream().collect(Collectors.toMap(Label::getName, Label::getValue));
  }

  protected static final String TSERVERS_NOT_UPGRADED_MESSAGE =
      "Cannot promote AutoFlags before all yb-tservers have been upgraded to the current version";

  protected static PromoteAutoFlagsResponse promoteAutoFlagsErrorResponse(
      ErrorCode code, String message) {
    return new PromoteAutoFlagsResponse(
        0,
        "uuid",
        PromoteAutoFlagsResponsePB.newBuilder()
            .setError(
                MasterErrorPB.newBuilder()
                    .setStatus(AppStatusPB.newBuilder().setCode(code).setMessage(message).build())
                    .setCode(MasterErrorPB.Code.UNKNOWN_ERROR)
                    .build())
            .build());
  }

  /** Gives the universe an active EAR key and makes KMS return it, or fail if kmsWorks is false. */
  protected EncryptionAtRestService<?> setUpUniverseKeyInKms(UUID universeUUID, boolean kmsWorks) {
    return setUpUniverseKeyInKms(universeUUID, kmsWorks, true);
  }

  protected EncryptionAtRestService<?> setUpUniverseKeyInKms(
      UUID universeUUID, boolean kmsWorks, boolean activateKey) {
    KmsConfig kmsConfig =
        KmsConfig.createKMSConfig(
            defaultCustomer.getUuid(), KeyProvider.AWS, Json.newObject(), "test-kms-config");
    byte[] keyRef = "some_key_ref".getBytes();
    EncryptionAtRestUtil.addKeyRef(universeUUID, kmsConfig.getConfigUUID(), keyRef);
    if (activateKey) {
      EncryptionAtRestUtil.activateKeyRef(universeUUID, kmsConfig.getConfigUUID(), keyRef);
    }
    EncryptionAtRestService<?> keyService = mock(EncryptionAtRestService.class);
    lenient().doReturn(keyService).when(mockEARManager).getServiceInstance(anyString());
    if (kmsWorks) {
      lenient()
          .when(keyService.retrieveKeyFromKms(any(), any(), any(), any()))
          .thenReturn("some_key_val".getBytes());
    } else {
      lenient()
          .when(keyService.retrieveKeyFromKms(any(), any(), any(), any()))
          .thenThrow(new RuntimeException("KMS key disabled"));
    }
    return keyService;
  }

  /** Puts the key from setUpUniverseKeyInKms in the YBA cache, as a key push does. */
  protected void cacheUniverseKey(UUID universeUUID) {
    EncryptionAtRestUtil.setUniverseKeyCacheEntry(
        universeUUID, "some_key_ref".getBytes(), "some_key_val".getBytes());
  }

  /** The KMS precheck subtask of the task. */
  protected TaskInfo getKmsCheck(TaskInfo taskInfo) {
    return taskInfo.getSubTasks().stream()
        .filter(t -> t.getTaskType() == TaskType.CheckUniverseKeyInKms)
        .findFirst()
        .orElseThrow(() -> new AssertionError("CheckUniverseKeyInKms did not run"));
  }

  protected void assertNoKmsCheck(TaskInfo taskInfo) {
    assertTrue(
        "CheckUniverseKeyInKms ran",
        taskInfo.getSubTasks().stream()
            .noneMatch(t -> t.getTaskType() == TaskType.CheckUniverseKeyInKms));
  }

  /** Saves a failed task of the type, to be the previous task of a retry. */
  protected UUID createFailedTask(TaskType taskType) {
    UUID taskUUID = UUID.randomUUID();
    TaskInfo task = new TaskInfo(taskType, taskUUID);
    task.setTaskParams(Json.newObject());
    task.setOwner("");
    task.setTaskState(TaskInfo.State.Failure);
    task.save();
    return taskUUID;
  }

  /** Asserts that the KMS precheck ran and failed with the KMS error. */
  protected void assertKmsCheckFailed(TaskInfo taskInfo) {
    TaskInfo check = getKmsCheck(taskInfo);
    assertEquals(TaskInfo.State.Failure, check.getTaskState());
    assertTrue(check.getErrorMessage(), check.getErrorMessage().contains("KMS key disabled"));
    assertTrue(
        check.getErrorMessage(),
        check.getErrorMessage().contains("yb.checks.kms_universe_key.enabled"));
  }
}
