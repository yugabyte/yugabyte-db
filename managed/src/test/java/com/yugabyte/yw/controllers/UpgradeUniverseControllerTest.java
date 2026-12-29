// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.controllers;

import static com.yugabyte.yw.common.AssertHelper.assertAuditEntry;
import static com.yugabyte.yw.common.AssertHelper.assertBadRequest;
import static com.yugabyte.yw.common.AssertHelper.assertOk;
import static com.yugabyte.yw.common.AssertHelper.assertPlatformException;
import static com.yugabyte.yw.common.AssertHelper.assertValue;
import static com.yugabyte.yw.common.ModelFactory.createUniverse;
import static com.yugabyte.yw.common.TestHelper.createTempFile;
import static com.yugabyte.yw.common.TestHelper.testDatabase;
import static org.hamcrest.CoreMatchers.allOf;
import static org.hamcrest.CoreMatchers.containsString;
import static org.hamcrest.CoreMatchers.equalTo;
import static org.hamcrest.CoreMatchers.notNullValue;
import static org.hamcrest.MatcherAssert.assertThat;
import static org.junit.Assert.assertEquals;
import static org.junit.Assert.assertFalse;
import static org.junit.Assert.assertNotEquals;
import static org.junit.Assert.assertNotNull;
import static org.junit.Assert.assertNull;
import static org.junit.Assert.assertThrows;
import static org.junit.Assert.assertTrue;
import static org.mockito.ArgumentMatchers.any;
import static org.mockito.ArgumentMatchers.anyString;
import static org.mockito.ArgumentMatchers.eq;
import static org.mockito.Mockito.mock;
import static org.mockito.Mockito.never;
import static org.mockito.Mockito.times;
import static org.mockito.Mockito.verify;
import static org.mockito.Mockito.when;
import static play.inject.Bindings.bind;
import static play.mvc.Http.Status.BAD_REQUEST;
import static play.mvc.Http.Status.FORBIDDEN;
import static play.test.Helpers.contentAsString;

import ch.qos.logback.classic.Logger;
import ch.qos.logback.classic.spi.ILoggingEvent;
import ch.qos.logback.core.read.ListAppender;
import com.fasterxml.jackson.databind.JsonNode;
import com.fasterxml.jackson.databind.ObjectMapper;
import com.fasterxml.jackson.databind.node.ObjectNode;
import com.google.common.collect.ImmutableList;
import com.google.common.collect.ImmutableMap;
import com.google.common.collect.ImmutableSet;
import com.typesafe.config.Config;
import com.yugabyte.yw.commissioner.Commissioner;
import com.yugabyte.yw.commissioner.Common;
import com.yugabyte.yw.commissioner.Common.CloudType;
import com.yugabyte.yw.commissioner.HealthChecker;
import com.yugabyte.yw.commissioner.tasks.UniverseTaskBase;
import com.yugabyte.yw.common.ApiUtils;
import com.yugabyte.yw.common.CloudUtilFactory;
import com.yugabyte.yw.common.CustomWsClientFactory;
import com.yugabyte.yw.common.CustomWsClientFactoryProvider;
import com.yugabyte.yw.common.FakeApiHelper;
import com.yugabyte.yw.common.FakeDBApplication;
import com.yugabyte.yw.common.KubernetesOverridesRedactor;
import com.yugabyte.yw.common.ModelFactory;
import com.yugabyte.yw.common.PlacementInfoUtil;
import com.yugabyte.yw.common.PlatformGuiceApplicationBaseTest;
import com.yugabyte.yw.common.PlatformServiceException;
import com.yugabyte.yw.common.RedactingService;
import com.yugabyte.yw.common.ReleaseContainer;
import com.yugabyte.yw.common.ReleaseManager;
import com.yugabyte.yw.common.ReleasesUtils;
import com.yugabyte.yw.common.TestHelper;
import com.yugabyte.yw.common.TestUtils;
import com.yugabyte.yw.common.Util;
import com.yugabyte.yw.common.XClusterUniverseService;
import com.yugabyte.yw.common.certmgmt.CertConfigType;
import com.yugabyte.yw.common.certmgmt.CertificateHelper;
import com.yugabyte.yw.common.config.DummyRuntimeConfigFactoryImpl;
import com.yugabyte.yw.common.config.GlobalConfKeys;
import com.yugabyte.yw.common.config.RuntimeConfGetter;
import com.yugabyte.yw.common.config.RuntimeConfigFactory;
import com.yugabyte.yw.common.gflags.AutoFlagUtil;
import com.yugabyte.yw.common.gflags.GFlagsUtil;
import com.yugabyte.yw.common.gflags.GFlagsValidation;
import com.yugabyte.yw.common.gflags.SpecificGFlags;
import com.yugabyte.yw.controllers.handlers.UniverseCRUDHandler;
import com.yugabyte.yw.forms.AZUpgradeStep;
import com.yugabyte.yw.forms.CanaryUpgradeConfig;
import com.yugabyte.yw.forms.CertificateParams;
import com.yugabyte.yw.forms.CertsRotateParams;
import com.yugabyte.yw.forms.FinalizeUpgradeParams;
import com.yugabyte.yw.forms.GFlagsUpgradeParams;
import com.yugabyte.yw.forms.ITaskParams;
import com.yugabyte.yw.forms.KubernetesOverridesUpgradeParams;
import com.yugabyte.yw.forms.ResizeNodeParams;
import com.yugabyte.yw.forms.RestartTaskParams;
import com.yugabyte.yw.forms.RollMaxBatchSize;
import com.yugabyte.yw.forms.RollbackUpgradeParams;
import com.yugabyte.yw.forms.SoftwareUpgradeParams;
import com.yugabyte.yw.forms.SystemdUpgradeParams;
import com.yugabyte.yw.forms.ThirdpartySoftwareUpgradeParams;
import com.yugabyte.yw.forms.TlsToggleParams;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams.ClusterType;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams.SoftwareUpgradeState;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams.UserIntent;
import com.yugabyte.yw.forms.UpgradeTaskParams;
import com.yugabyte.yw.forms.UpgradeTaskParams.UpgradeOption;
import com.yugabyte.yw.forms.UpgradeWithGFlags;
import com.yugabyte.yw.forms.VMImageUpgradeParams;
import com.yugabyte.yw.models.AvailabilityZone;
import com.yugabyte.yw.models.CertificateInfo;
import com.yugabyte.yw.models.Customer;
import com.yugabyte.yw.models.CustomerTask;
import com.yugabyte.yw.models.InstanceType;
import com.yugabyte.yw.models.Provider;
import com.yugabyte.yw.models.Region;
import com.yugabyte.yw.models.TaskInfo;
import com.yugabyte.yw.models.Universe;
import com.yugabyte.yw.models.Users;
import com.yugabyte.yw.models.extended.FinalizeUpgradeInfoResponse;
import com.yugabyte.yw.models.helpers.CloudSpecificInfo;
import com.yugabyte.yw.models.helpers.NodeDetails;
import com.yugabyte.yw.models.helpers.NodeDetails.NodeState;
import com.yugabyte.yw.models.helpers.PlacementInfo;
import com.yugabyte.yw.models.helpers.PlacementInfo.PlacementAZ;
import com.yugabyte.yw.models.helpers.PlacementInfo.PlacementCloud;
import com.yugabyte.yw.models.helpers.PlacementInfo.PlacementRegion;
import com.yugabyte.yw.models.helpers.TaskType;
import java.io.File;
import java.io.IOException;
import java.security.NoSuchAlgorithmException;
import java.util.ArrayList;
import java.util.Date;
import java.util.HashMap;
import java.util.HashSet;
import java.util.List;
import java.util.Map;
import java.util.Optional;
import java.util.Set;
import java.util.UUID;
import java.util.function.Consumer;
import junitparams.JUnitParamsRunner;
import junitparams.Parameters;
import org.apache.commons.io.FileUtils;
import org.junit.After;
import org.junit.Before;
import org.junit.Rule;
import org.junit.Test;
import org.junit.runner.RunWith;
import org.mockito.ArgumentCaptor;
import org.mockito.Mock;
import org.mockito.junit.MockitoJUnit;
import org.mockito.junit.MockitoRule;
import org.slf4j.LoggerFactory;
import play.Application;
import play.inject.guice.GuiceApplicationBuilder;
import play.libs.Json;
import play.mvc.Result;

@RunWith(JUnitParamsRunner.class)
public class UpgradeUniverseControllerTest extends PlatformGuiceApplicationBaseTest {

  @Rule public MockitoRule rule = MockitoJUnit.rule();

  private Customer customer;
  private String authToken;

  private static Commissioner mockCommissioner;
  private Config mockConfig;
  private CertificateHelper certificateHelper;
  private AutoFlagUtil mockAutoFlagUtil;
  private GFlagsValidation mockGFlagsValidation;
  private XClusterUniverseService mockXClusterUniverseService;
  private CloudUtilFactory mockCloudUtilFactory;
  private ReleaseManager mockReleaseManager;

  private Universe defaultUniverse;
  private Universe k8sUniverse;
  private Users user;

  private final String TMP_CHART_PATH =
      "/tmp/yugaware_tests/" + getClass().getSimpleName() + "/charts";
  private final String TMP_CERTS_PATH = "/tmp/" + getClass().getSimpleName() + "/certs";

  @Mock RuntimeConfigFactory mockRuntimeConfigFactory;

  @Mock ReleasesUtils mockReleasesUtils;

  String cert1Contents =
      "-----BEGIN CERTIFICATE-----\n"
          + "MIIDEjCCAfqgAwIBAgIUEdzNoxkMLrZCku6H1jQ4pUgPtpQwDQYJKoZIhvcNAQEL\n"
          + "BQAwLzERMA8GA1UECgwIWXVnYWJ5dGUxGjAYBgNVBAMMEUNBIGZvciBZdWdhYnl0\n"
          + "ZURCMB4XDTIwMTIyMzA3MjU1MVoXDTIxMDEyMjA3MjU1MVowLzERMA8GA1UECgwI\n"
          + "WXVnYWJ5dGUxGjAYBgNVBAMMEUNBIGZvciBZdWdhYnl0ZURCMIIBIjANBgkqhkiG\n"
          + "9w0BAQEFAAOCAQ8AMIIBCgKCAQEAuLPcCR1KpVSs3B2515xNAR8ntfhOM5JjLl6Y\n"
          + "WjqoyRQ4wiOg5fGQpvjsearpIntr5t6uMevpzkDMYY4U21KbIW8Vvg/kXiASKMmM\n"
          + "W4ToH3Q0NfgLUNb5zJ8df3J2JZ5CgGSpipL8VPWsuSZvrqL7V77n+ndjMTUBNf57\n"
          + "eW4VjzYq+YQhyloOlXtlfWT6WaAsoaVOlbU0GK4dE2rdeo78p2mS2wQZSBDXovpp\n"
          + "0TX4zhT6LsJaRBZe49GE4SMkxz74alK1ezRvFcrPiNKr5NOYYG9DUUqFHWg47Bmw\n"
          + "KbiZ5dLdyxgWRDbanwl2hOMfExiJhHE7pqgr8XcizCiYuUzlDwIDAQABoyYwJDAO\n"
          + "BgNVHQ8BAf8EBAMCAuQwEgYDVR0TAQH/BAgwBgEB/wIBATANBgkqhkiG9w0BAQsF\n"
          + "AAOCAQEAVI3NTJVNX4XTcVAxXXGumqCbKu9CCLhXxaJb+J8YgmMQ+s9lpmBuC1eB\n"
          + "38YFdSEG9dKXZukdQcvpgf4ryehtvpmk03s/zxNXC5237faQQqejPX5nm3o35E3I\n"
          + "ZQqN3h+mzccPaUvCaIlvYBclUAt4VrVt/W66kLFPsfUqNKVxm3B56VaZuQL1ZTwG\n"
          + "mrIYBoaVT/SmEeIX9PNjlTpprDN/oE25fOkOxwHyI9ydVFkMCpBNRv+NisQN9c+R\n"
          + "/SBXfs+07aqFgrGTte6/I4VZ/6vz2cWMwZU+TUg/u0fc0Y9RzOuJrZBV2qPAtiEP\n"
          + "YvtLjmJF//b3rsty6NFIonSVgq6Nqw==\n"
          + "-----END CERTIFICATE-----\n";

  String cert2Contents =
      "-----BEGIN CERTIFICATE-----\n"
          + "MIIDAjCCAeqgAwIBAgIGAXVCiJ4gMA0GCSqGSIb3DQEBCwUAMC4xFjAUBgNVBAMM\n"
          + "DXliLWFkbWluLXRlc3QxFDASBgNVBAoMC2V4YW1wbGUuY29tMB4XDTIwMTAxOTIw\n"
          + "MjQxMVoXDTIxMTAxOTIwMjQxMVowLjEWMBQGA1UEAwwNeWItYWRtaW4tdGVzdDEU\n"
          + "MBIGA1UECgwLZXhhbXBsZS5jb20wggEiMA0GCSqGSIb3DQEBAQUAA4IBDwAwggEK\n"
          + "AoIBAQCw8Mk+/MK0mP67ZEKL7cGyTzggau57MzTApveLfGF1Snln/Y7wGzgbskaM\n"
          + "0udz46es9HdaC/jT+PzMAAD9MCtAe5YYSL2+lmWT+WHdeJWF4XC/AVkjqj81N6OS\n"
          + "Uxio6ww0S9cAoDmF3gZlmkRwQcsruiZ1nVyQ7l+5CerQ02JwYBIYolUu/1qMruDD\n"
          + "pLsJ9LPWXPw2JsgYWyuEB5W1xEPDl6+QLTEVCFc9oN6wJOJgf0Y6OQODBrDRxddT\n"
          + "8h0mgJ6yzmkerR8VA0bknPQFeruWNJ/4PKDO9Itk5MmmYU/olvT5zMJ79K8RSvhN\n"
          + "+3gO8N7tcswaRP7HbEUmuVTtjFDlAgMBAAGjJjAkMBIGA1UdEwEB/wQIMAYBAf8C\n"
          + "AQEwDgYDVR0PAQH/BAQDAgLkMA0GCSqGSIb3DQEBCwUAA4IBAQCB10NLTyuqSD8/\n"
          + "HmbkdmH7TM1q0V/2qfrNQW86ywVKNHlKaZp9YlAtBcY5SJK37DJJH0yKM3GYk/ee\n"
          + "4aI566aj65gQn+wte9QfqzeotfVLQ4ZlhhOjDVRqSJVUdiW7yejHQLnqexdOpPQS\n"
          + "vwi73Fz0zGNxqnNjSNtka1rmduGwP0fiU3WKtHJiPL9CQFtRKdIlskKUlXg+WulM\n"
          + "x9yw5oa6xpsbCzSoS31fxYg71KAxVvKJYumdKV3ElGU/+AK1y4loyHv/kPp+59fF\n"
          + "9Q8gq/A6vGFjoZtVuuKUlasbMocle4Y9/nVxqIxWtc+aZ8mmP//J5oVXyzPs56dM\n"
          + "E1pTE1HS\n"
          + "-----END CERTIFICATE-----\n";

  @Override
  protected Application provideApplication() {
    mockCommissioner = mock(Commissioner.class);
    mockConfig = mock(Config.class);
    mockAutoFlagUtil = mock(AutoFlagUtil.class);
    mockGFlagsValidation = mock(GFlagsValidation.class);
    mockXClusterUniverseService = mock(XClusterUniverseService.class);
    mockCloudUtilFactory = mock(CloudUtilFactory.class);
    mockReleaseManager = mock(ReleaseManager.class);

    when(mockConfig.getBoolean("yb.cloud.enabled")).thenReturn(false);
    when(mockConfig.getString("yb.storage.path")).thenReturn("/tmp/" + getClass().getSimpleName());
    ReleaseManager.ReleaseMetadata rm =
        ReleaseManager.ReleaseMetadata.create("1.0.0")
            .withChartPath(TMP_CHART_PATH + "/uuct_yugabyte-1.0.0-helm.tar.gz");
    when(mockReleaseManager.getReleaseByVersion(any()))
        .thenReturn(new ReleaseContainer(rm, mockCloudUtilFactory, mockConfig, mockReleasesUtils));
    when(mockConfig.getString("yb.security.type")).thenReturn("");
    when(mockConfig.getString("yb.security.clientID")).thenReturn("");
    when(mockConfig.getString("yb.security.secret")).thenReturn("");
    when(mockConfig.getString("yb.security.oidcScope")).thenReturn("");
    when(mockConfig.getString("yb.security.discoveryURI")).thenReturn("");

    when(mockConfig.getInt("yb.fs_stateless.max_files_count_persist")).thenReturn(100);
    when(mockConfig.getBoolean("yb.fs_stateless.suppress_error")).thenReturn(true);
    when(mockConfig.getLong("yb.fs_stateless.max_file_size_bytes")).thenReturn((long) 10000);
    when(mockConfig.getString("ybc.compatible_db_version")).thenReturn("2.15.0.0-b1");
    when(mockRuntimeConfigFactory.globalRuntimeConf()).thenReturn(mockConfig);
    try {
      when(mockGFlagsValidation.getGFlagDetails(anyString(), anyString(), anyString()))
          .thenReturn(Optional.empty());
    } catch (IOException e) {
      e.printStackTrace();
    }

    return new GuiceApplicationBuilder()
        .configure(testDatabase())
        .overrides(bind(Commissioner.class).toInstance(mockCommissioner))
        .overrides(
            bind(RuntimeConfigFactory.class)
                .toInstance(new DummyRuntimeConfigFactoryImpl(mockConfig)))
        .overrides(bind(ReleaseManager.class).toInstance(mockReleaseManager))
        .overrides(bind(AutoFlagUtil.class).toInstance(mockAutoFlagUtil))
        .overrides(bind(GFlagsValidation.class).toInstance(mockGFlagsValidation))
        .overrides(bind(XClusterUniverseService.class).toInstance(mockXClusterUniverseService))
        .overrides(bind(HealthChecker.class).toInstance(mock(HealthChecker.class)))
        .overrides(
            bind(CustomWsClientFactory.class).toProvider(CustomWsClientFactoryProvider.class))
        .build();
  }

  private <T extends UpgradeTaskParams> Result runUpgrade(
      Universe universe, Consumer<T> paramsConsumer, Class<T> paramsClass, String upgradePath) {
    String url =
        String.format(
            "/api/customers/%s/universes/%s/upgrade/%s",
            customer.getUuid(), universe.getUniverseUUID(), upgradePath);
    T params = Json.fromJson(Json.toJson(universe.getUniverseDetails()), paramsClass);
    params.upgradeOption = UpgradeOption.ROLLING_UPGRADE;
    paramsConsumer.accept(params);
    JsonNode body = Json.toJson(params);
    return FakeApiHelper.doRequestWithAuthTokenAndBody(
        app, "POST", url, user.createAuthToken(), body);
  }

  private void verifyNoActions() {
    verify(mockCommissioner, times(0)).submit(any(TaskType.class), any(ITaskParams.class));
    assertAuditEntry(0, customer.getUuid());
  }

  @Before
  public void setUp() {
    customer = ModelFactory.testCustomer();
    user = ModelFactory.testUser(customer);
    authToken = user.createAuthToken();
    certificateHelper = new CertificateHelper(app.injector().instanceOf(RuntimeConfGetter.class));
    new File(TMP_CHART_PATH).mkdirs();
    createTempFile(TMP_CHART_PATH, "uuct_yugabyte-1.0.0-helm.tar.gz", "Sample helm chart data");
    defaultUniverse = ModelFactory.createUniverse("Test Universe2", customer.getId());
    defaultUniverse = ModelFactory.addNodesToUniverse(defaultUniverse.getUniverseUUID(), 3);
    k8sUniverse = ModelFactory.createUniverse("k8s", customer.getId(), Common.CloudType.kubernetes);
    when(mockConfig.hasPath(any())).thenReturn(true);
    when(mockRuntimeConfigFactory.forUniverse(any())).thenReturn(mockConfig);
  }

  @After
  public void tearDown() throws IOException {
    FileUtils.deleteDirectory(new File(TMP_CERTS_PATH));
    FileUtils.deleteDirectory(new File(TMP_CHART_PATH));
  }

  @Test
  public void testRestartNonRollingK8sError() {
    k8sUniverse.updateConfig(Map.of(Universe.HELM2_LEGACY, "true"));
    k8sUniverse.save();
    PlatformServiceException exception =
        assertThrows(
            PlatformServiceException.class,
            () ->
                runUpgrade(
                    k8sUniverse,
                    p -> p.upgradeOption = UpgradeTaskParams.UpgradeOption.NON_ROLLING_UPGRADE,
                    RestartTaskParams.class,
                    "restart"));
    assertTrue(
        exception
            .getUserVisibleMessage()
            .contains("Can perform only a rolling upgrade on a Kubernetes universe"));
    verifyNoActions();
  }

  @Test
  public void testRestartK8sHelm3Error() {
    PlatformServiceException exception =
        assertThrows(
            PlatformServiceException.class,
            () -> runUpgrade(k8sUniverse, p -> {}, RestartTaskParams.class, "restart"));
    assertTrue(exception.getUserVisibleMessage().contains("as it is not helm 3 compatible"));
    verifyNoActions();
  }

  @Test
  public void testRestartUniverseRolling() {
    UUID fakeTaskUUID = FakeDBApplication.buildTaskInfo(null, TaskType.RestartUniverse);
    when(mockCommissioner.submit(any(), any())).thenReturn(fakeTaskUUID);
    UUID universeUUID = createUniverse(customer.getId()).getUniverseUUID();

    String url =
        "/api/customers/" + customer.getUuid() + "/universes/" + universeUUID + "/upgrade/restart";
    ObjectNode bodyJson = Json.newObject().put("upgradeOption", "Rolling");
    Result result = doRequestWithAuthTokenAndBody("POST", url, authToken, bodyJson);

    assertOk(result);
    JsonNode json = Json.parse(contentAsString(result));
    assertValue(json, "taskUUID", fakeTaskUUID.toString());

    ArgumentCaptor<UpgradeTaskParams> argCaptor = ArgumentCaptor.forClass(UpgradeTaskParams.class);
    verify(mockCommissioner, times(1)).submit(eq(TaskType.RestartUniverse), argCaptor.capture());

    UpgradeTaskParams taskParams = argCaptor.getValue();
    assertEquals(UpgradeOption.ROLLING_UPGRADE, taskParams.upgradeOption);

    CustomerTask task = CustomerTask.find.query().where().eq("task_uuid", fakeTaskUUID).findOne();
    assertNotNull(task);
    assertThat(task.getCustomerUUID(), allOf(notNullValue(), equalTo(customer.getUuid())));
    assertThat(task.getTargetName(), allOf(notNullValue(), equalTo("Test Universe")));
    assertThat(
        task.getType(), allOf(notNullValue(), equalTo(CustomerTask.TaskType.RestartUniverse)));
    assertAuditEntry(1, customer.getUuid());
  }

  @Test
  public void testRestartUniverseRollingWithBatchSize() {
    UUID fakeTaskUUID = FakeDBApplication.buildTaskInfo(null, TaskType.RestartUniverse);
    when(mockCommissioner.submit(any(), any())).thenReturn(fakeTaskUUID);
    UUID universeUUID = createUniverse(customer.getId()).getUniverseUUID();

    String url =
        "/api/customers/" + customer.getUuid() + "/universes/" + universeUUID + "/upgrade/restart";
    ObjectNode bodyJson = Json.newObject().put("upgradeOption", "Rolling");
    bodyJson.set(
        "rollMaxBatchSize",
        Json.newObject().put("primaryBatchSize", 2).put("readReplicaBatchSize", 2));
    Result result = doRequestWithAuthTokenAndBody("POST", url, authToken, bodyJson);

    assertOk(result);
    ArgumentCaptor<UpgradeTaskParams> argCaptor = ArgumentCaptor.forClass(UpgradeTaskParams.class);
    verify(mockCommissioner, times(1)).submit(eq(TaskType.RestartUniverse), argCaptor.capture());

    UpgradeTaskParams taskParams = argCaptor.getValue();
    assertEquals(UpgradeOption.ROLLING_UPGRADE, taskParams.upgradeOption);
    assertNotNull(taskParams.rollMaxBatchSize);
    assertEquals(Integer.valueOf(2), taskParams.rollMaxBatchSize.getPrimaryBatchSize());
    assertEquals(Integer.valueOf(2), taskParams.rollMaxBatchSize.getReadReplicaBatchSize());
    assertAuditEntry(1, customer.getUuid());
  }

  @Test
  public void testRestartUniverseRejectsNonPositivePrimaryBatchSize() {
    UUID universeUUID = createUniverse(customer.getId()).getUniverseUUID();
    String url =
        "/api/customers/" + customer.getUuid() + "/universes/" + universeUUID + "/upgrade/restart";

    for (int batchSize : new int[] {0, -1}) {
      ObjectNode bodyJson = Json.newObject().put("upgradeOption", "Rolling");
      bodyJson.set(
          "rollMaxBatchSize",
          Json.newObject().put("primaryBatchSize", batchSize).put("readReplicaBatchSize", 1));
      Result result =
          assertPlatformException(
              () -> doRequestWithAuthTokenAndBody("POST", url, authToken, bodyJson));
      assertBadRequest(
          result, "rollMaxBatchSize.primaryBatchSize must be at least 1, got " + batchSize);
    }
    verify(mockCommissioner, never()).submit(any(), any());
    assertAuditEntry(0, customer.getUuid());
  }

  @Test
  public void testRestartUniverseRejectsNonPositiveReadReplicaBatchSize() {
    UUID universeUUID = createUniverse(customer.getId()).getUniverseUUID();
    String url =
        "/api/customers/" + customer.getUuid() + "/universes/" + universeUUID + "/upgrade/restart";

    for (int batchSize : new int[] {0, -1}) {
      ObjectNode bodyJson = Json.newObject().put("upgradeOption", "Rolling");
      bodyJson.set(
          "rollMaxBatchSize",
          Json.newObject().put("primaryBatchSize", 1).put("readReplicaBatchSize", batchSize));
      Result result =
          assertPlatformException(
              () -> doRequestWithAuthTokenAndBody("POST", url, authToken, bodyJson));
      assertBadRequest(
          result, "rollMaxBatchSize.readReplicaBatchSize must be at least 1, got " + batchSize);
    }
    verify(mockCommissioner, never()).submit(any(), any());
    assertAuditEntry(0, customer.getUuid());
  }

  @Test
  public void testNonPositiveBatchSizeRejectedOnlyOnFirstTry() {
    Universe universe = createUniverse(customer.getId());
    RestartTaskParams params = new RestartTaskParams();
    params.upgradeOption = UpgradeOption.ROLLING_UPGRADE;
    params.rollMaxBatchSize = RollMaxBatchSize.of(0, 0);

    assertThrows(
        PlatformServiceException.class, () -> params.verifyParams(universe, true /* isFirstTry */));
    // A retry cannot correct the stored value, so validation must let it through and rely on the
    // partition iterator's clamp to roll sequentially instead.
    params.verifyParams(universe, false /* isFirstTry */);
  }

  @Test
  public void testRestartK8sUniverseRollingWithBatchSize() {
    UUID fakeTaskUUID =
        FakeDBApplication.buildTaskInfo(null, TaskType.RestartUniverseKubernetesUpgrade);
    when(mockCommissioner.submit(any(), any())).thenReturn(fakeTaskUUID);
    k8sUniverse.updateConfig(Map.of(Universe.HELM2_LEGACY, "true"));
    k8sUniverse.save();

    Result result =
        runUpgrade(
            k8sUniverse,
            p -> p.rollMaxBatchSize = RollMaxBatchSize.of(2, 2),
            RestartTaskParams.class,
            "restart");
    assertOk(result);

    ArgumentCaptor<RestartTaskParams> argCaptor = ArgumentCaptor.forClass(RestartTaskParams.class);
    verify(mockCommissioner, times(1))
        .submit(eq(TaskType.RestartUniverseKubernetesUpgrade), argCaptor.capture());
    RestartTaskParams taskParams = argCaptor.getValue();
    assertEquals(UpgradeOption.ROLLING_UPGRADE, taskParams.upgradeOption);
    assertNotNull(taskParams.rollMaxBatchSize);
    assertEquals(Integer.valueOf(2), taskParams.rollMaxBatchSize.getPrimaryBatchSize());
    assertEquals(Integer.valueOf(2), taskParams.rollMaxBatchSize.getReadReplicaBatchSize());
    assertAuditEntry(1, customer.getUuid());
  }

  @Test
  public void testKubernetesOverridesUpgradeWithLineBreakInGFlag() {
    Universe universe = prepareK8sUniverseForOverridesUpgrade("Overrides Line Break Universe");
    Result result =
        assertPlatformException(
            () ->
                runUpgrade(
                    universe,
                    p -> p.universeOverrides = "gflags:\n  tserver:\n    tmp_dir: \"/tmp\\n--a=b\"",
                    KubernetesOverridesUpgradeParams.class,
                    "kubernetes_overrides"));
    assertBadRequest(result, "GFlag tmp_dir cannot contain a line break");
    verify(mockCommissioner, never()).submit(any(), any());
  }

  @Test
  public void testKubernetesOverridesUpgradeCannotReadFipsGFlagFromEnvOnFipsUniverse() {
    Universe universe = prepareK8sUniverseForOverridesUpgrade("Overrides FIPS Env Universe");
    Universe fipsUniverse =
        Universe.saveDetails(
            universe.getUniverseUUID(), u -> u.getUniverseDetails().fipsEnabled = true);
    Result result =
        assertPlatformException(
            () ->
                runUpgrade(
                    fipsUniverse,
                    p ->
                        p.universeOverrides =
                            "gflags:\n  tserver:\n    tryfromenv: openssl_require_fips\n"
                                + "tserver:\n  extraEnv:\n"
                                + "  - name: FLAGS_openssl_require_fips\n    value: \"false\"",
                    KubernetesOverridesUpgradeParams.class,
                    "kubernetes_overrides"));
    assertBadRequest(
        result,
        "A FIPS enabled universe cannot read openssl_require_fips from the environment, but"
            + " tryfromenv in the Kubernetes universe overrides (gflags.tserver) lists it.");
    verify(mockCommissioner, never()).submit(any(), any());
  }

  @Test
  public void testKubernetesOverridesUpgradeCannotDisableFipsOnFipsUniverse() {
    Universe universe = prepareK8sUniverseForOverridesUpgrade("Overrides FIPS Universe");
    universe =
        Universe.saveDetails(
            universe.getUniverseUUID(),
            u -> {
              UniverseDefinitionTaskParams details = u.getUniverseDetails();
              details.fipsEnabled = true;
              u.setUniverseDetails(details);
            });

    Universe fipsUniverse = universe;
    Result result =
        assertPlatformException(
            () ->
                runUpgrade(
                    fipsUniverse,
                    p ->
                        p.universeOverrides =
                            "gflags:\n  tserver:\n    openssl_require_fips: \"false\"",
                    KubernetesOverridesUpgradeParams.class,
                    "kubernetes_overrides"));
    assertBadRequest(
        result,
        "A FIPS enabled universe needs openssl_require_fips set to true or left unset, but the"
            + " Kubernetes universe overrides (gflags.tserver) set it to false.");
    verify(mockCommissioner, never()).submit(any(), any());
  }

  private static final String K8S_OVERRIDES =
      "gflags:\n  tserver:\n    ycql_ldap_bind_passwd: dummy-bind-pass\n";

  private Universe prepareK8sUniverseWithLdapOverrides(String universeName) {
    when(mockConfig.getBoolean(GlobalConfKeys.enableGFlagsSensitiveDataApiRedaction.getKey()))
        .thenReturn(true);
    Universe universe = prepareK8sUniverseForOverridesUpgrade(universeName);
    return Universe.saveDetails(
        universe.getUniverseUUID(),
        u -> {
          UserIntent userIntent = u.getUniverseDetails().getPrimaryCluster().userIntent;
          userIntent.universeOverrides = K8S_OVERRIDES;
          userIntent.azOverrides = new HashMap<>(Map.of("az-1", K8S_OVERRIDES));
        });
  }

  @Test
  public void testKubernetesOverridesUpgradeRestoresRedactedLdapSecrets() {
    UUID fakeTaskUUID = FakeDBApplication.buildTaskInfo(null, TaskType.KubernetesOverridesUpgrade);
    when(mockCommissioner.submit(any(), any())).thenReturn(fakeTaskUUID);
    Universe universe = prepareK8sUniverseWithLdapOverrides("Overrides LDAP Universe");
    String redacted = KubernetesOverridesRedactor.redact(K8S_OVERRIDES);
    String edit = "tserver:\n  podLabels:\n    env: test\n";

    Result result =
        runUpgrade(
            universe,
            p -> {
              p.universeOverrides = redacted + edit;
              p.azOverrides = new HashMap<>(Map.of("az-1", redacted));
            },
            KubernetesOverridesUpgradeParams.class,
            "kubernetes_overrides");
    assertOk(result);

    ArgumentCaptor<KubernetesOverridesUpgradeParams> argCaptor =
        ArgumentCaptor.forClass(KubernetesOverridesUpgradeParams.class);
    verify(mockCommissioner).submit(eq(TaskType.KubernetesOverridesUpgrade), argCaptor.capture());
    assertEquals(K8S_OVERRIDES + edit, argCaptor.getValue().universeOverrides);
    assertEquals(Map.of("az-1", K8S_OVERRIDES), argCaptor.getValue().azOverrides);
  }

  @Test
  public void testKubernetesOverridesUpgradeWithRedactedOverridesUnchanged() {
    Universe universe = prepareK8sUniverseWithLdapOverrides("Overrides Unchanged Universe");
    String redacted = KubernetesOverridesRedactor.redact(K8S_OVERRIDES);
    // Restored first, they equal the stored overrides.
    Result result =
        assertPlatformException(
            () ->
                runUpgrade(
                    universe,
                    p -> {
                      p.universeOverrides = redacted;
                      p.azOverrides = new HashMap<>(Map.of("az-1", redacted));
                    },
                    KubernetesOverridesUpgradeParams.class,
                    "kubernetes_overrides"));
    assertBadRequest(result, "No kubernetes overrides modified.");
    verify(mockCommissioner, never()).submit(any(), any());
  }

  @Test
  public void testKubernetesOverridesUpgradeRejectsRedactedInNewAz() {
    Universe universe = prepareK8sUniverseWithLdapOverrides("Overrides New AZ Universe");
    String redacted = KubernetesOverridesRedactor.redact(K8S_OVERRIDES);
    Result result =
        assertPlatformException(
            () ->
                runUpgrade(
                    universe,
                    p -> p.azOverrides = new HashMap<>(Map.of("az-1", redacted, "az-2", redacted)),
                    KubernetesOverridesUpgradeParams.class,
                    "kubernetes_overrides"));
    assertBadRequest(result, "Kubernetes overrides of AZ az-2");
    verify(mockCommissioner, never()).submit(any(), any());
  }

  @Test
  public void testKubernetesResizeRestoresRedactedOverrides() {
    UUID fakeTaskUUID = FakeDBApplication.buildTaskInfo(null, TaskType.UpdateKubernetesDiskSize);
    when(mockCommissioner.submit(any(), any())).thenReturn(fakeTaskUUID);
    Universe universe = prepareK8sUniverseWithLdapOverrides("Resize LDAP Universe");
    String redacted = KubernetesOverridesRedactor.redact(K8S_OVERRIDES);

    Result result =
        runUpgrade(
            universe,
            p -> {
              p.setForceResizeNode(true);
              UserIntent userIntent = p.getPrimaryCluster().userIntent;
              userIntent.universeOverrides = redacted;
              userIntent.azOverrides = new HashMap<>(Map.of("az-1", redacted));
            },
            ResizeNodeParams.class,
            "resize_node");
    assertOk(result);

    // The resize task runs the edit's overrides check and applies the request's overrides.
    ArgumentCaptor<ResizeNodeParams> argCaptor = ArgumentCaptor.forClass(ResizeNodeParams.class);
    verify(mockCommissioner).submit(eq(TaskType.UpdateKubernetesDiskSize), argCaptor.capture());
    UserIntent submitted = argCaptor.getValue().getPrimaryCluster().userIntent;
    assertEquals(K8S_OVERRIDES, submitted.universeOverrides);
    assertEquals(Map.of("az-1", K8S_OVERRIDES), submitted.azOverrides);
  }

  @Test
  public void testKubernetesResizeRejectsRedactedOverridesInANewAz() {
    Universe universe = prepareK8sUniverseWithLdapOverrides("Resize New AZ Universe");
    String redacted = KubernetesOverridesRedactor.redact(K8S_OVERRIDES);
    Result result =
        assertPlatformException(
            () ->
                runUpgrade(
                    universe,
                    p -> {
                      p.setForceResizeNode(true);
                      p.getPrimaryCluster().userIntent.azOverrides =
                          new HashMap<>(Map.of("az-1", redacted, "az-2", redacted));
                    },
                    ResizeNodeParams.class,
                    "resize_node"));
    assertBadRequest(result, "Kubernetes overrides of AZ az-2");
    verify(mockCommissioner, never()).submit(any(), any());
  }

  @Test
  public void testKubernetesOverridesUpgradeKeepsStoredGFlags() {
    UUID fakeTaskUUID = FakeDBApplication.buildTaskInfo(null, TaskType.KubernetesOverridesUpgrade);
    when(mockCommissioner.submit(any(), any())).thenReturn(fakeTaskUUID);
    Universe universe = prepareK8sUniverseForOverridesUpgrade("Overrides GFlags Universe");
    SpecificGFlags stored =
        SpecificGFlags.construct(Map.of("master-flag", "1"), Map.of("tserver-flag", "2"));
    universe =
        Universe.saveDetails(
            universe.getUniverseUUID(),
            u -> {
              UserIntent userIntent = u.getUniverseDetails().getPrimaryCluster().userIntent;
              userIntent.specificGFlags = stored.clone();
              userIntent.masterGFlags = new HashMap<>(Map.of("master-flag", "1"));
              userIntent.tserverGFlags = new HashMap<>(Map.of("tserver-flag", "2"));
            });

    Result result =
        runUpgrade(
            universe,
            p -> {
              p.universeOverrides = "tserver:\n  podLabels:\n    env: test";
              UserIntent userIntent = p.getPrimaryCluster().userIntent;
              userIntent.specificGFlags =
                  SpecificGFlags.construct(Map.of("master-flag", "1"), Map.of("tserver-flag", "3"));
              userIntent.tserverGFlags = new HashMap<>(Map.of("tserver-flag", "3"));
            },
            KubernetesOverridesUpgradeParams.class,
            "kubernetes_overrides");
    assertOk(result);

    // The Kubernetes upgrade tasks pass these clusters' gflags to Helm.
    ArgumentCaptor<KubernetesOverridesUpgradeParams> argCaptor =
        ArgumentCaptor.forClass(KubernetesOverridesUpgradeParams.class);
    verify(mockCommissioner).submit(eq(TaskType.KubernetesOverridesUpgrade), argCaptor.capture());
    UserIntent submitted = argCaptor.getValue().getPrimaryCluster().userIntent;
    assertEquals(stored, submitted.specificGFlags);
    assertEquals(Map.of("master-flag", "1"), submitted.masterGFlags);
    assertEquals(Map.of("tserver-flag", "2"), submitted.tserverGFlags);
  }

  @Test
  public void testKubernetesOverridesUpgradeWithBatchSize() {
    UUID fakeTaskUUID = FakeDBApplication.buildTaskInfo(null, TaskType.KubernetesOverridesUpgrade);
    when(mockCommissioner.submit(any(), any())).thenReturn(fakeTaskUUID);
    Universe universe = prepareK8sUniverseForOverridesUpgrade("Overrides Batch Universe");

    Result result =
        runUpgrade(
            universe,
            p -> {
              p.universeOverrides = "tserver:\n  podLabels:\n    env: test";
              p.rollMaxBatchSize = RollMaxBatchSize.of(2, 2);
            },
            KubernetesOverridesUpgradeParams.class,
            "kubernetes_overrides");
    assertOk(result);

    ArgumentCaptor<KubernetesOverridesUpgradeParams> argCaptor =
        ArgumentCaptor.forClass(KubernetesOverridesUpgradeParams.class);
    verify(mockCommissioner, times(1))
        .submit(eq(TaskType.KubernetesOverridesUpgrade), argCaptor.capture());
    KubernetesOverridesUpgradeParams taskParams = argCaptor.getValue();
    assertEquals(UpgradeOption.ROLLING_UPGRADE, taskParams.upgradeOption);
    assertEquals("tserver:\n  podLabels:\n    env: test", taskParams.universeOverrides);
    assertNotNull(taskParams.rollMaxBatchSize);
    assertEquals(Integer.valueOf(2), taskParams.rollMaxBatchSize.getPrimaryBatchSize());
    assertEquals(Integer.valueOf(2), taskParams.rollMaxBatchSize.getReadReplicaBatchSize());
    assertAuditEntry(1, customer.getUuid());
  }

  @Test
  public void testRestartUniverseNonRolling() {
    UUID fakeTaskUUID = FakeDBApplication.buildTaskInfo(null, TaskType.RestartUniverse);
    when(mockCommissioner.submit(any(), any())).thenReturn(fakeTaskUUID);
    UUID universeUUID = createUniverse(customer.getId()).getUniverseUUID();

    String url =
        "/api/customers/" + customer.getUuid() + "/universes/" + universeUUID + "/upgrade/restart";
    ObjectNode bodyJson = Json.newObject().put("upgradeOption", "Non-Rolling");
    Result result = doRequestWithAuthTokenAndBody("POST", url, authToken, bodyJson);

    assertOk(result);
    JsonNode json = Json.parse(contentAsString(result));
    assertValue(json, "taskUUID", fakeTaskUUID.toString());

    ArgumentCaptor<UpgradeTaskParams> argCaptor = ArgumentCaptor.forClass(UpgradeTaskParams.class);
    verify(mockCommissioner, times(1)).submit(eq(TaskType.RestartUniverse), argCaptor.capture());

    UpgradeTaskParams taskParams = argCaptor.getValue();
    assertEquals(UpgradeOption.NON_ROLLING_UPGRADE, taskParams.upgradeOption);

    CustomerTask task = CustomerTask.find.query().where().eq("task_uuid", fakeTaskUUID).findOne();
    assertNotNull(task);
    assertThat(task.getCustomerUUID(), allOf(notNullValue(), equalTo(customer.getUuid())));
    assertThat(task.getTargetName(), allOf(notNullValue(), equalTo("Test Universe")));
    assertThat(
        task.getType(), allOf(notNullValue(), equalTo(CustomerTask.TaskType.RestartUniverse)));
    assertAuditEntry(1, customer.getUuid());
  }

  // Software upgrade

  @Test
  public void testSoftwareUpgradesNonRestartError() {
    PlatformServiceException exception =
        assertThrows(
            PlatformServiceException.class,
            () ->
                runUpgrade(
                    defaultUniverse,
                    p -> p.upgradeOption = UpgradeTaskParams.UpgradeOption.NON_RESTART_UPGRADE,
                    SoftwareUpgradeParams.class,
                    "software"));
    assertTrue(
        exception.getUserVisibleMessage().contains("Software upgrade cannot be non restart"));
    verifyNoActions();
  }

  @Test
  public void testSoftwareUpgradesNoVersionError() {
    PlatformServiceException exception =
        assertThrows(
            PlatformServiceException.class,
            () -> runUpgrade(defaultUniverse, p -> {}, SoftwareUpgradeParams.class, "software"));
    assertTrue(exception.getUserVisibleMessage().contains("Invalid Yugabyte software version"));
    verifyNoActions();
  }

  @Test
  public void testSoftwareUpgradesSameVersionError() {
    PlatformServiceException exception =
        assertThrows(
            PlatformServiceException.class,
            () ->
                runUpgrade(
                    defaultUniverse,
                    p -> {
                      p.upgradeOption = UpgradeTaskParams.UpgradeOption.ROLLING_UPGRADE;
                      p.ybSoftwareVersion =
                          defaultUniverse
                              .getUniverseDetails()
                              .getPrimaryCluster()
                              .userIntent
                              .ybSoftwareVersion;
                    },
                    SoftwareUpgradeParams.class,
                    "software"));
    assertTrue(exception.getUserVisibleMessage().contains("Software version is already"));
    verifyNoActions();
  }

  @Test
  @Parameters({"software", "db_version"})
  public void testSoftwareUpgradeToDisabledReleaseFails(String upgradePath) {
    stubDisabledRelease();
    PlatformServiceException exception =
        assertThrows(
            PlatformServiceException.class,
            () ->
                runUpgrade(
                    defaultUniverse,
                    p -> {
                      p.ybSoftwareVersion = "2.21.0.0-b1";
                    },
                    SoftwareUpgradeParams.class,
                    upgradePath));
    assertTrue(exception.getUserVisibleMessage().contains("Release 2.21.0.0-b1 is not ACTIVE"));
    verifyNoActions();
  }

  @Test
  public void testRollbackUpgradeAllowedWhenReleaseDisabled() {
    TestHelper.updateUniverseSoftwareUpgradeState(
        defaultUniverse, SoftwareUpgradeState.PreFinalize);
    TestHelper.updateUniverseIsRollbackAllowed(defaultUniverse, true);
    stubDisabledRelease();
    UUID fakeTaskUUID = FakeDBApplication.buildTaskInfo(null, TaskType.RollbackUpgrade);
    when(mockCommissioner.submit(any(), any())).thenReturn(fakeTaskUUID);

    Result result = runUpgrade(defaultUniverse, p -> {}, RollbackUpgradeParams.class, "rollback");
    assertOk(result);
    verify(mockCommissioner, times(1)).submit(eq(TaskType.RollbackUpgrade), any());
  }

  private void stubDisabledRelease() {
    ReleaseManager.ReleaseMetadata rm = ReleaseManager.ReleaseMetadata.create("2.21.0.0-b1");
    rm.state = ReleaseManager.ReleaseState.DISABLED;
    when(mockReleaseManager.getReleaseByVersion(any()))
        .thenReturn(new ReleaseContainer(rm, mockCloudUtilFactory, mockConfig, mockReleasesUtils));
  }

  @Test
  public void testSoftwareUpgradesLowerVersionError() {
    PlatformServiceException exception =
        assertThrows(
            PlatformServiceException.class,
            () ->
                runUpgrade(
                    defaultUniverse,
                    p -> {
                      p.upgradeOption = UpgradeTaskParams.UpgradeOption.ROLLING_UPGRADE;
                      p.ybSoftwareVersion = "2.15.7.5-b99";
                    },
                    SoftwareUpgradeParams.class,
                    "software"));
    assertTrue(
        exception.getUserVisibleMessage().contains("DB version downgrades are not recommended"));
    verifyNoActions();
  }

  @Test
  public void testSoftwareUpgradeWithValidParams() {
    UUID fakeTaskUUID = FakeDBApplication.buildTaskInfo(null, TaskType.SoftwareUpgrade);
    when(mockCommissioner.submit(any(), any())).thenReturn(fakeTaskUUID);

    String url =
        "/api/customers/"
            + customer.getUuid()
            + "/universes/"
            + defaultUniverse.getUniverseUUID()
            + "/upgrade/software";
    ObjectNode bodyJson = Json.newObject().put("ybSoftwareVersion", "0.0.1");
    Result result = doRequestWithAuthTokenAndBody("POST", url, authToken, bodyJson);

    assertOk(result);
    JsonNode json = Json.parse(contentAsString(result));
    assertValue(json, "taskUUID", fakeTaskUUID.toString());

    ArgumentCaptor<SoftwareUpgradeParams> argCaptor =
        ArgumentCaptor.forClass(SoftwareUpgradeParams.class);
    verify(mockCommissioner, times(1)).submit(eq(TaskType.SoftwareUpgrade), argCaptor.capture());

    SoftwareUpgradeParams taskParams = argCaptor.getValue();
    assertEquals(UpgradeOption.ROLLING_UPGRADE, taskParams.upgradeOption);
    assertEquals("0.0.1", taskParams.ybSoftwareVersion);
    assertEquals(false, taskParams.rollbackSupport);

    CustomerTask task = CustomerTask.find.query().where().eq("task_uuid", fakeTaskUUID).findOne();
    assertNotNull(task);
    assertThat(task.getCustomerUUID(), allOf(notNullValue(), equalTo(customer.getUuid())));
    assertThat(task.getTargetName(), allOf(notNullValue(), equalTo("Test Universe2")));
    assertThat(
        task.getType(), allOf(notNullValue(), equalTo(CustomerTask.TaskType.SoftwareUpgrade)));
    assertAuditEntry(1, customer.getUuid());
    task.setCompletionTime(new Date());
    task.save();

    // Software upgrade with rollback support.
    url =
        "/api/customers/"
            + customer.getUuid()
            + "/universes/"
            + defaultUniverse.getUniverseUUID()
            + "/upgrade/db_version";
    fakeTaskUUID = FakeDBApplication.buildTaskInfo(null, TaskType.SoftwareUpgradeYB);
    when(mockCommissioner.submit(any(), any())).thenReturn(fakeTaskUUID);
    bodyJson.put("ybSoftwareVersion", "2.20.3.0-b1");
    TestHelper.updateUniverseVersion(defaultUniverse, "2.20.2.0-b1");
    result = doRequestWithAuthTokenAndBody("POST", url, authToken, bodyJson);
    assertOk(result);
    json = Json.parse(contentAsString(result));
    assertValue(json, "taskUUID", fakeTaskUUID.toString());

    verify(mockCommissioner, times(1)).submit(eq(TaskType.SoftwareUpgradeYB), argCaptor.capture());
    taskParams = argCaptor.getValue();
    assertEquals(UpgradeOption.ROLLING_UPGRADE, taskParams.upgradeOption);
    assertEquals("2.20.3.0-b1", taskParams.ybSoftwareVersion);
    assertEquals(true, taskParams.rollbackSupport);

    task = CustomerTask.find.query().where().eq("task_uuid", fakeTaskUUID).findOne();
    assertNotNull(task);
    assertThat(task.getCustomerUUID(), allOf(notNullValue(), equalTo(customer.getUuid())));
    assertThat(task.getTargetName(), allOf(notNullValue(), equalTo("Test Universe2")));
    assertThat(
        task.getType(), allOf(notNullValue(), equalTo(CustomerTask.TaskType.SoftwareUpgrade)));
    assertAuditEntry(2, customer.getUuid());
  }

  @Test
  public void testSoftwareUpgradeWithCanaryConfig() {
    UUID validPrimaryAzUuid = UUID.randomUUID();
    PlacementInfo placementInfo = new PlacementInfo();
    PlacementCloud cloud = new PlacementCloud();
    cloud.uuid = UUID.randomUUID();
    cloud.code = "aws";
    PlacementRegion region = new PlacementRegion();
    region.uuid = UUID.randomUUID();
    region.code = "region-1";
    PlacementAZ az = new PlacementAZ();
    az.uuid = validPrimaryAzUuid;
    az.name = "az-1";
    az.replicationFactor = 1;
    region.azList = new ArrayList<>();
    region.azList.add(az);
    cloud.regionList = new ArrayList<>();
    cloud.regionList.add(region);
    placementInfo.cloudList = new ArrayList<>();
    placementInfo.cloudList.add(cloud);

    Universe universeWithPlacement =
        ModelFactory.createUniverse(
            "CanaryUpgradeUniverse",
            UUID.randomUUID(),
            customer.getId(),
            Common.CloudType.aws,
            placementInfo);
    universeWithPlacement.getUniverseDetails().softwareUpgradeState =
        UniverseDefinitionTaskParams.SoftwareUpgradeState.Ready;
    universeWithPlacement.save();

    AZUpgradeStep step = new AZUpgradeStep();
    step.azUUID = validPrimaryAzUuid;
    step.pauseAfterTserverUpgrade = true;
    CanaryUpgradeConfig canaryConfig = new CanaryUpgradeConfig();
    canaryConfig.pauseAfterMasters = true;
    canaryConfig.primaryClusterAZSteps = List.of(step);

    UUID fakeTaskUUID = FakeDBApplication.buildTaskInfo(null, TaskType.SoftwareUpgrade);
    when(mockCommissioner.submit(any(), any())).thenReturn(fakeTaskUUID);

    Result result =
        runUpgrade(
            universeWithPlacement,
            p -> {
              SoftwareUpgradeParams sp = (SoftwareUpgradeParams) p;
              // Use preview-to-preview upgrade (2.19.0.0-b1) to avoid preview/stable version check
              sp.ybSoftwareVersion = "2.19.0.0-b1";
              sp.canaryUpgradeConfig = canaryConfig;
            },
            SoftwareUpgradeParams.class,
            "software");

    assertOk(result);
    ArgumentCaptor<SoftwareUpgradeParams> argCaptor =
        ArgumentCaptor.forClass(SoftwareUpgradeParams.class);
    verify(mockCommissioner, times(1)).submit(eq(TaskType.SoftwareUpgrade), argCaptor.capture());
    SoftwareUpgradeParams taskParams = argCaptor.getValue();
    assertEquals("2.19.0.0-b1", taskParams.ybSoftwareVersion);
    assertNotNull(taskParams.canaryUpgradeConfig);
    assertTrue(taskParams.canaryUpgradeConfig.pauseAfterMasters);
    assertNotNull(taskParams.canaryUpgradeConfig.primaryClusterAZSteps);
    assertEquals(1, taskParams.canaryUpgradeConfig.primaryClusterAZSteps.size());
    assertEquals(
        validPrimaryAzUuid, taskParams.canaryUpgradeConfig.primaryClusterAZSteps.get(0).azUUID);
    assertTrue(
        taskParams.canaryUpgradeConfig.primaryClusterAZSteps.get(0).pauseAfterTserverUpgrade);
  }

  @Test
  public void testResumeCanarySoftwareUpgradeSuccess() {
    when(mockConfig.getBoolean("yb.upgrade.enable_canary_upgrade")).thenReturn(true);
    UUID taskUUID = FakeDBApplication.buildTaskInfo(null, TaskType.SoftwareUpgradeYB);
    TaskInfo taskInfo = TaskInfo.getOrBadRequest(taskUUID);
    taskInfo.setTaskState(TaskInfo.State.Paused);
    SoftwareUpgradeParams storedParams = new SoftwareUpgradeParams();
    storedParams.setUniverseUUID(defaultUniverse.getUniverseUUID());
    storedParams.ybSoftwareVersion = "2.21.0.0-b2";
    storedParams.clusters.add(defaultUniverse.getUniverseDetails().getPrimaryCluster());
    taskInfo.setTaskParams(Json.toJson(storedParams));
    taskInfo.save();

    TaskInfo subTask = new TaskInfo(TaskType.WaitForDuration, UUID.randomUUID());
    subTask.setParentUuid(taskUUID);
    subTask.setPosition(0);
    subTask.setTaskState(TaskInfo.State.Success);
    subTask.setTaskParams(Json.newObject());
    subTask.setOwner("test");
    subTask.save();

    defaultUniverse =
        Universe.saveDetails(
            defaultUniverse.getUniverseUUID(),
            u -> {
              UniverseDefinitionTaskParams details = u.getUniverseDetails();
              details.softwareUpgradeState = SoftwareUpgradeState.Paused;
              details.placementModificationTaskUuid = taskUUID;
              u.setUniverseDetails(details);
            });

    when(mockCommissioner.submit(any(TaskType.class), any(ITaskParams.class), any(UUID.class)))
        .thenReturn(taskUUID);

    String url =
        "/api/customers/"
            + customer.getUuid()
            + "/universes/"
            + defaultUniverse.getUniverseUUID()
            + "/upgrade/resume_canary";
    ObjectNode bodyJson = Json.newObject().put("taskUUID", taskUUID.toString());
    Result result = doRequestWithAuthTokenAndBody("POST", url, authToken, bodyJson);

    assertOk(result);
    JsonNode json = Json.parse(contentAsString(result));
    assertValue(json, "taskUUID", taskUUID.toString());
    assertValue(json, "resourceUUID", defaultUniverse.getUniverseUUID().toString());
    verify(mockCommissioner, times(1))
        .submit(eq(TaskType.SoftwareUpgradeYB), any(SoftwareUpgradeParams.class), eq(taskUUID));
    assertAuditEntry(1, customer.getUuid());
  }

  @Test
  public void testResumeCanarySoftwareUpgradeInvalidTaskUUID() {
    UUID nonExistentTaskUUID = UUID.randomUUID();

    String url =
        "/api/customers/"
            + customer.getUuid()
            + "/universes/"
            + defaultUniverse.getUniverseUUID()
            + "/upgrade/resume_canary";
    ObjectNode bodyJson = Json.newObject().put("taskUUID", nonExistentTaskUUID.toString());

    assertPlatformException(() -> doRequestWithAuthTokenAndBody("POST", url, authToken, bodyJson));
    verify(mockCommissioner, times(0))
        .submit(any(TaskType.class), any(ITaskParams.class), any(UUID.class));
    assertAuditEntry(0, customer.getUuid());
  }

  @Test
  public void testResumeCanarySoftwareUpgradeWrongUniverse() {
    Universe otherUniverse = ModelFactory.createUniverse("Other Universe", customer.getId());
    UUID taskUUID = FakeDBApplication.buildTaskInfo(null, TaskType.SoftwareUpgradeYB);
    TaskInfo taskInfo = TaskInfo.getOrBadRequest(taskUUID);
    taskInfo.setTaskState(TaskInfo.State.Paused);
    SoftwareUpgradeParams storedParams = new SoftwareUpgradeParams();
    storedParams.setUniverseUUID(otherUniverse.getUniverseUUID());
    storedParams.clusters.add(otherUniverse.getUniverseDetails().getPrimaryCluster());
    taskInfo.setTaskParams(Json.toJson(storedParams));
    taskInfo.save();

    otherUniverse =
        Universe.saveDetails(
            otherUniverse.getUniverseUUID(),
            u -> {
              UniverseDefinitionTaskParams details = u.getUniverseDetails();
              details.softwareUpgradeState = SoftwareUpgradeState.Paused;
              details.updatingTaskUUID = taskUUID;
              u.setUniverseDetails(details);
            });

    String url =
        "/api/customers/"
            + customer.getUuid()
            + "/universes/"
            + defaultUniverse.getUniverseUUID()
            + "/upgrade/resume_canary";
    ObjectNode bodyJson = Json.newObject().put("taskUUID", taskUUID.toString());

    assertPlatformException(() -> doRequestWithAuthTokenAndBody("POST", url, authToken, bodyJson));
    verify(mockCommissioner, times(0))
        .submit(any(TaskType.class), any(ITaskParams.class), any(UUID.class));
    assertAuditEntry(0, customer.getUuid());
  }

  @Test
  public void testSoftwareUpgradeNonRolling() {
    UUID fakeTaskUUID = FakeDBApplication.buildTaskInfo(null, TaskType.SoftwareUpgrade);
    when(mockCommissioner.submit(any(), any())).thenReturn(fakeTaskUUID);
    UUID universeUUID = createUniverse(customer.getId()).getUniverseUUID();

    String url =
        "/api/customers/" + customer.getUuid() + "/universes/" + universeUUID + "/upgrade/software";
    ObjectNode bodyJson =
        Json.newObject()
            .put("ybSoftwareVersion", "new-version")
            .put("upgradeOption", "Non-Rolling");
    Result result = doRequestWithAuthTokenAndBody("POST", url, authToken, bodyJson);

    assertOk(result);
    JsonNode json = Json.parse(contentAsString(result));
    assertValue(json, "taskUUID", fakeTaskUUID.toString());

    ArgumentCaptor<SoftwareUpgradeParams> argCaptor =
        ArgumentCaptor.forClass(SoftwareUpgradeParams.class);
    verify(mockCommissioner, times(1)).submit(eq(TaskType.SoftwareUpgrade), argCaptor.capture());

    SoftwareUpgradeParams taskParams = argCaptor.getValue();
    assertEquals(UpgradeOption.NON_ROLLING_UPGRADE, taskParams.upgradeOption);
    assertEquals("new-version", taskParams.ybSoftwareVersion);

    CustomerTask task = CustomerTask.find.query().where().eq("task_uuid", fakeTaskUUID).findOne();
    assertNotNull(task);
    assertThat(task.getCustomerUUID(), allOf(notNullValue(), equalTo(customer.getUuid())));
    assertThat(task.getTargetName(), allOf(notNullValue(), equalTo("Test Universe")));
    assertThat(
        task.getType(), allOf(notNullValue(), equalTo(CustomerTask.TaskType.SoftwareUpgrade)));
    assertAuditEntry(1, customer.getUuid());
  }

  @Test
  public void testSoftwareUpgradeWithKubernetesUniverse() {
    UUID fakeTaskUUID = FakeDBApplication.buildTaskInfo(null, TaskType.UpgradeKubernetesUniverse);
    when(mockCommissioner.submit(any(), any())).thenReturn(fakeTaskUUID);
    Universe universe = createUniverse("Test Universe", customer.getId(), CloudType.kubernetes);
    Map<String, String> universeConfig = new HashMap<>();
    universeConfig.put(Universe.HELM2_LEGACY, "helm");
    universe.setConfig(universeConfig);
    universe.save();

    String url =
        "/api/customers/"
            + customer.getUuid()
            + "/universes/"
            + universe.getUniverseUUID()
            + "/upgrade/software";
    ObjectNode bodyJson = Json.newObject().put("ybSoftwareVersion", "new-version");
    Result result = doRequestWithAuthTokenAndBody("POST", url, authToken, bodyJson);

    assertOk(result);
    JsonNode json = Json.parse(contentAsString(result));
    assertValue(json, "taskUUID", fakeTaskUUID.toString());

    ArgumentCaptor<SoftwareUpgradeParams> argCaptor =
        ArgumentCaptor.forClass(SoftwareUpgradeParams.class);
    verify(mockCommissioner, times(1))
        .submit(eq(TaskType.SoftwareKubernetesUpgrade), argCaptor.capture());

    SoftwareUpgradeParams taskParams = argCaptor.getValue();
    assertEquals(UpgradeOption.ROLLING_UPGRADE, taskParams.upgradeOption);
    assertEquals("new-version", taskParams.ybSoftwareVersion);

    CustomerTask task = CustomerTask.find.query().where().eq("task_uuid", fakeTaskUUID).findOne();
    assertNotNull(task);
    assertThat(task.getCustomerUUID(), allOf(notNullValue(), equalTo(customer.getUuid())));
    assertThat(task.getTargetName(), allOf(notNullValue(), equalTo("Test Universe")));
    assertThat(
        task.getType(), allOf(notNullValue(), equalTo(CustomerTask.TaskType.SoftwareUpgrade)));
    assertAuditEntry(1, customer.getUuid());
    task.setCompletionTime(new Date());
    task.save();

    // Software Upgrade with rollback support
    url =
        "/api/customers/"
            + customer.getUuid()
            + "/universes/"
            + universe.getUniverseUUID()
            + "/upgrade/db_version";
    fakeTaskUUID = FakeDBApplication.buildTaskInfo(null, TaskType.SoftwareKubernetesUpgradeYB);
    when(mockCommissioner.submit(any(), any())).thenReturn(fakeTaskUUID);
    bodyJson.put("ybSoftwareVersion", "2.20.3.0-b1");
    TestHelper.updateUniverseVersion(universe, "2.20.2.0-b1");
    result = doRequestWithAuthTokenAndBody("POST", url, authToken, bodyJson);
    assertOk(result);
    json = Json.parse(contentAsString(result));
    assertValue(json, "taskUUID", fakeTaskUUID.toString());
    verify(mockCommissioner, times(1))
        .submit(eq(TaskType.SoftwareKubernetesUpgradeYB), argCaptor.capture());
    taskParams = argCaptor.getValue();
    assertEquals(UpgradeOption.ROLLING_UPGRADE, taskParams.upgradeOption);
    assertEquals("2.20.3.0-b1", taskParams.ybSoftwareVersion);
    assertEquals(true, taskParams.rollbackSupport);
    task = CustomerTask.find.query().where().eq("task_uuid", fakeTaskUUID).findOne();
    assertNotNull(task);
    assertThat(task.getCustomerUUID(), allOf(notNullValue(), equalTo(customer.getUuid())));
    assertThat(task.getTargetName(), allOf(notNullValue(), equalTo("Test Universe")));
    assertThat(
        task.getType(), allOf(notNullValue(), equalTo(CustomerTask.TaskType.SoftwareUpgrade)));
    assertAuditEntry(2, customer.getUuid());
  }

  @Test
  public void testSoftwareUpgradePreCheck() throws IOException {
    Universe universe1 = createUniverse(customer.getId());
    String url =
        "/api/customers/"
            + customer.getUuid()
            + "/universes/"
            + universe1.getUniverseUUID()
            + "/upgrade/software/precheck";
    ObjectNode bodyJson = Json.newObject();
    bodyJson.put("ybSoftwareVersion", "2.19.2.0-b1");
    PlatformServiceException err =
        assertThrows(
            PlatformServiceException.class,
            () -> {
              doRequestWithAuthTokenAndBody("POST", url, authToken, bodyJson);
            });
    assertEquals("No software upgrade info available for this universe", err.getMessage());
    bodyJson.put("ybSoftwareVersion", "2.20.2.0-b2");
    err =
        assertThrows(
            PlatformServiceException.class,
            () -> {
              doRequestWithAuthTokenAndBody("POST", url, authToken, bodyJson);
            });
    assertEquals("No software upgrade info available for this universe", err.getMessage());
    TestHelper.updateUniverseVersion(universe1, "2.20.2.0-b1");
    when(mockAutoFlagUtil.upgradeRequireFinalize(anyString(), anyString())).thenReturn(true);
    Result result = doRequestWithAuthTokenAndBody("POST", url, authToken, bodyJson);
    assertOk(result);
    JsonNode json = Json.parse(contentAsString(result));
    assertEquals(true, json.get("finalizeRequired").asBoolean());
    when(mockAutoFlagUtil.upgradeRequireFinalize(anyString(), anyString())).thenReturn(false);
    result = doRequestWithAuthTokenAndBody("POST", url, authToken, bodyJson);
    json = Json.parse(contentAsString(result));
    assertEquals(false, json.get("finalizeRequired").asBoolean());
  }

  @Test
  public void testFinalizeUpgradeInfo() throws IOException {
    Universe universe1 = createUniverse(customer.getId());
    String url =
        "/api/customers/"
            + customer.getUuid()
            + "/universes/"
            + universe1.getUniverseUUID()
            + "/upgrade/finalize/info";
    PlatformServiceException err =
        assertThrows(
            PlatformServiceException.class,
            () -> {
              doRequestWithAuthToken("GET", url, authToken);
            });
    assertEquals("No finalize upgrade info available for this universe", err.getMessage());
    TestHelper.updateUniverseVersion(universe1, "2.20.2.0-b1");
    Universe universe2 = createUniverse("test-2");
    Set<UUID> impactedUniverses = ImmutableSet.of(universe2.getUniverseUUID());
    when(mockXClusterUniverseService.getXClusterTargetUniverseSetToBeImpactedWithUpgradeFinalize(
            any()))
        .thenReturn(impactedUniverses);
    Result result = doRequestWithAuthToken("GET", url, authToken);
    assertOk(result);
    JsonNode json = Json.parse(contentAsString(result));
    ObjectMapper mapper = new ObjectMapper();
    FinalizeUpgradeInfoResponse response =
        mapper.convertValue(json, FinalizeUpgradeInfoResponse.class);
    assertEquals(
        universe2.getUniverseUUID(),
        response.getImpactedXClusterConnectedUniverse().get(0).universeUUID);
  }

  @Test
  @Parameters({
    "Ready",
    "UpgradeFailed",
    "Upgrading",
    "PreFinalize",
    "Finalizing",
    "FinalizeFailed",
    "RollingBack",
    "RollbackFailed"
  })
  public void testSoftwareUpgradeWithState(SoftwareUpgradeState state) {
    TestHelper.updateUniverseSoftwareUpgradeState(defaultUniverse, state);
    if (SoftwareUpgradeParams.ALLOWED_UNIVERSE_SOFTWARE_UPGRADE_STATE_SET.contains(state)) {
      UUID fakeTaskUUID = FakeDBApplication.buildTaskInfo(null, TaskType.SoftwareUpgradeYB);
      when(mockCommissioner.submit(any(), any())).thenReturn(fakeTaskUUID);
      Result result =
          runUpgrade(
              defaultUniverse,
              p -> {
                p.ybSoftwareVersion = "2.21.0.0-b1";
              },
              SoftwareUpgradeParams.class,
              "software");
      assertOk(result);
    } else {
      PlatformServiceException exception =
          assertThrows(
              PlatformServiceException.class,
              () ->
                  runUpgrade(
                      defaultUniverse,
                      p -> {
                        p.ybSoftwareVersion = "2.21.0.0-b1";
                      },
                      SoftwareUpgradeParams.class,
                      "software"));
      assertEquals(
          exception.getMessage(),
          "Software upgrade cannot be preformed on universe in state " + state);
      verifyNoActions();
    }
  }

  // RollBack Upgrade

  @Test
  @Parameters({
    "Ready",
    "UpgradeFailed",
    "Upgrading",
    "PreFinalize",
    "Paused",
    "Finalizing",
    "FinalizeFailed",
    "RollingBack",
    "RollbackFailed"
  })
  public void testRollbackUpgrade(SoftwareUpgradeState state) {
    TestHelper.updateUniverseSoftwareUpgradeState(defaultUniverse, state);
    if (RollbackUpgradeParams.ALLOWED_UNIVERSE_ROLLBACK_UPGRADE_STATE_SET.contains(state)) {
      PlatformServiceException exception =
          assertThrows(
              PlatformServiceException.class,
              () -> runUpgrade(defaultUniverse, p -> {}, RollbackUpgradeParams.class, "rollback"));
      assertEquals(
          exception.getMessage(),
          "Cannot rollback software upgrade as previous upgrade was finalized");
      TestHelper.updateUniverseIsRollbackAllowed(defaultUniverse, true);
      // exception =
      //     assertThrows(
      //         PlatformServiceException.class,
      //         () -> runUpgrade(defaultUniverse, p -> {}, RollbackUpgradeParams.class,
      // "rollback"));
      // assertEquals(
      //     exception.getMessage(),
      //     "Cannot rollback software upgrade as previous upgrade was finalized");
      // TestHelper.updateUniversePrevSoftwareConfig(
      //     defaultUniverse, new UniverseDefinitionTaskParams.PrevYBSoftwareConfig());
      UUID fakeTaskUUID = FakeDBApplication.buildTaskInfo(null, TaskType.RollbackUpgrade);
      when(mockCommissioner.submit(any(), any())).thenReturn(fakeTaskUUID);
      Result result = runUpgrade(defaultUniverse, p -> {}, RollbackUpgradeParams.class, "rollback");
      assertOk(result);
      JsonNode json = Json.parse(contentAsString(result));
      assertValue(json, "taskUUID", fakeTaskUUID.toString());

      ArgumentCaptor<RollbackUpgradeParams> argCaptor =
          ArgumentCaptor.forClass(RollbackUpgradeParams.class);
      verify(mockCommissioner, times(1)).submit(eq(TaskType.RollbackUpgrade), argCaptor.capture());
      verify(mockCommissioner, times(1)).submit(eq(TaskType.RollbackUpgrade), argCaptor.capture());
      RollbackUpgradeParams taskParams = argCaptor.getValue();
      assertEquals(UpgradeOption.ROLLING_UPGRADE, taskParams.upgradeOption);

      CustomerTask task = CustomerTask.find.query().where().eq("task_uuid", fakeTaskUUID).findOne();
      assertNotNull(task);
      assertThat(task.getCustomerUUID(), allOf(notNullValue(), equalTo(customer.getUuid())));
      assertThat(task.getTargetName(), allOf(notNullValue(), equalTo(defaultUniverse.getName())));
      assertThat(
          task.getType(), allOf(notNullValue(), equalTo(CustomerTask.TaskType.RollbackUpgrade)));
      assertAuditEntry(1, customer.getUuid());
    } else {
      PlatformServiceException exception =
          assertThrows(
              PlatformServiceException.class,
              () -> runUpgrade(defaultUniverse, p -> {}, RollbackUpgradeParams.class, "rollback"));
      assertEquals(
          exception.getMessage(),
          "Cannot rollback software upgrade on the universe in state " + state);
      verifyNoActions();
    }
  }

  @Test
  public void testRollbackKubernetesUpgrade() {
    UUID fakeTaskUUID = FakeDBApplication.buildTaskInfo(null, TaskType.RollbackKubernetesUpgrade);
    when(mockCommissioner.submit(any(), any())).thenReturn(fakeTaskUUID);
    Universe universe = createUniverse("Test Universe", customer.getId(), CloudType.kubernetes);
    Map<String, String> universeConfig = new HashMap<>();
    universeConfig.put(Universe.HELM2_LEGACY, "helm");
    universe.setConfig(universeConfig);
    universe.save();

    TestHelper.updateUniverseSoftwareUpgradeState(universe, SoftwareUpgradeState.PreFinalize);
    TestHelper.updateUniverseIsRollbackAllowed(universe, true);
    TestHelper.updateUniversePrevSoftwareConfig(
        universe, new UniverseDefinitionTaskParams.PrevYBSoftwareConfig());

    Result result = runUpgrade(universe, p -> {}, RollbackUpgradeParams.class, "rollback");
    assertOk(result);
    JsonNode json = Json.parse(contentAsString(result));
    assertValue(json, "taskUUID", fakeTaskUUID.toString());

    ArgumentCaptor<RollbackUpgradeParams> argCaptor =
        ArgumentCaptor.forClass(RollbackUpgradeParams.class);
    verify(mockCommissioner, times(1))
        .submit(eq(TaskType.RollbackKubernetesUpgrade), argCaptor.capture());

    RollbackUpgradeParams taskParams = argCaptor.getValue();
    assertEquals(UpgradeOption.ROLLING_UPGRADE, taskParams.upgradeOption);

    CustomerTask task = CustomerTask.find.query().where().eq("task_uuid", fakeTaskUUID).findOne();
    assertNotNull(task);
    assertThat(task.getCustomerUUID(), allOf(notNullValue(), equalTo(customer.getUuid())));
    assertThat(task.getTargetName(), allOf(notNullValue(), equalTo("Test Universe")));
    assertThat(
        task.getType(), allOf(notNullValue(), equalTo(CustomerTask.TaskType.RollbackUpgrade)));
    assertAuditEntry(1, customer.getUuid());
  }

  // Finalize Upgrade

  @Test
  @Parameters({
    "Ready",
    "UpgradeFailed",
    "Upgrading",
    "PreFinalize",
    "Finalizing",
    "FinalizeFailed",
    "RollingBack",
    "RollbackFailed"
  })
  public void testFinalizeUpgrade(SoftwareUpgradeState state) {
    TestHelper.updateUniverseSoftwareUpgradeState(defaultUniverse, state);
    if (FinalizeUpgradeParams.ALLOWED_FINALIZE_SOFTWARE_UPGRADE_STATE_SET.contains(state)) {
      UUID fakeTaskUUID = FakeDBApplication.buildTaskInfo(null, TaskType.FinalizeUpgrade);
      when(mockCommissioner.submit(any(), any())).thenReturn(fakeTaskUUID);
      Result result = runUpgrade(defaultUniverse, p -> {}, FinalizeUpgradeParams.class, "finalize");
      assertOk(result);
      assertOk(result);
      JsonNode json = Json.parse(contentAsString(result));
      assertValue(json, "taskUUID", fakeTaskUUID.toString());
      CustomerTask task = CustomerTask.find.query().where().eq("task_uuid", fakeTaskUUID).findOne();
      assertNotNull(task);
      assertThat(task.getCustomerUUID(), allOf(notNullValue(), equalTo(customer.getUuid())));
      assertThat(task.getTargetName(), allOf(notNullValue(), equalTo(defaultUniverse.getName())));
      assertThat(
          task.getType(), allOf(notNullValue(), equalTo(CustomerTask.TaskType.FinalizeUpgrade)));
      assertAuditEntry(1, customer.getUuid());
    } else {
      PlatformServiceException exception =
          assertThrows(
              PlatformServiceException.class,
              () -> runUpgrade(defaultUniverse, p -> {}, FinalizeUpgradeParams.class, "finalize"));
      assertEquals(
          exception.getMessage(),
          "Cannot finalize Software upgrade on universe which are in state " + state);
      verifyNoActions();
    }
  }

  // GFlags upgrade

  @Test
  @Parameters({
    "Ready",
    "UpgradeFailed",
    "Upgrading",
    "PreFinalize",
    "Finalizing",
    "FinalizeFailed",
    "RollingBack",
    "RollbackFailed"
  })
  public void testGFlagsUpgradeWithState(SoftwareUpgradeState state) {
    TestHelper.updateUniverseSoftwareUpgradeState(defaultUniverse, state);
    if (state.equals(SoftwareUpgradeState.Ready)) {
      UUID fakeTaskUUID = FakeDBApplication.buildTaskInfo(null, TaskType.GFlagsUpgrade);
      when(mockCommissioner.submit(any(), any())).thenReturn(fakeTaskUUID);
      Result result =
          runUpgrade(
              defaultUniverse,
              p -> {
                p.masterGFlags = Map.of("k1", "v1");
                p.tserverGFlags = Map.of("k1", "v1");
              },
              GFlagsUpgradeParams.class,
              "gflags");
      assertOk(result);
    } else {
      PlatformServiceException exception =
          assertThrows(
              PlatformServiceException.class,
              () ->
                  runUpgrade(
                      defaultUniverse,
                      p -> {
                        p.masterGFlags = Map.of("k1", "v1");
                        p.tserverGFlags = Map.of("k1", "v1");
                      },
                      GFlagsUpgradeParams.class,
                      "gflags"));
      assertEquals(exception.getMessage(), "Cannot upgrade gflags on universe in state " + state);
      verifyNoActions();
    }
  }

  @Test
  public void testGFlagsUpgradeWithSameFlags() {
    UUID fakeTaskUUID = UUID.randomUUID();
    when(mockCommissioner.submit(any(), any())).thenReturn(fakeTaskUUID);

    Universe universe = createUniverse(customer.getId());
    Universe.UniverseUpdater updater =
        universeObject -> {
          UniverseDefinitionTaskParams universeDetails = universeObject.getUniverseDetails();
          UserIntent userIntent = universeDetails.getPrimaryCluster().userIntent;
          userIntent.masterGFlags = ImmutableMap.of("master-flag", "123");
          userIntent.tserverGFlags = ImmutableMap.of("tserver-flag", "456");
          universeObject.setUniverseDetails(universeDetails);
        };
    Universe.saveDetails(universe.getUniverseUUID(), updater);

    String url =
        "/api/customers/"
            + customer.getUuid()
            + "/universes/"
            + universe.getUniverseUUID()
            + "/upgrade/gflags";
    JsonNode masterGFlags = Json.parse("{ \"master-flag\": \"123\"}");
    JsonNode tserverGFlags = Json.parse("{ \"tserver-flag\": \"456\"}");
    ObjectNode bodyJson = Json.newObject().put("upgradeOption", "Non-Rolling");
    bodyJson.set("masterGFlags", masterGFlags);
    bodyJson.set("tserverGFlags", tserverGFlags);
    Result result =
        assertPlatformException(
            () -> doRequestWithAuthTokenAndBody("POST", url, authToken, bodyJson));
    assertBadRequest(result, "No changes in gflags (modify specificGflags in cluster)");

    ArgumentCaptor<GFlagsUpgradeParams> argCaptor =
        ArgumentCaptor.forClass(GFlagsUpgradeParams.class);
    verify(mockCommissioner, times(0)).submit(eq(TaskType.GFlagsUpgrade), argCaptor.capture());

    assertNull(CustomerTask.find.query().where().eq("task_uuid", fakeTaskUUID).findOne());
    assertAuditEntry(0, customer.getUuid());
  }

  @Test
  public void testDeleteGFlagsThroughNonRestartOption() {
    UUID fakeTaskUUID = UUID.randomUUID();
    when(mockCommissioner.submit(any(), any())).thenReturn(fakeTaskUUID);

    Universe universe = createUniverse(customer.getId());
    Universe.UniverseUpdater updater =
        universeObject -> {
          UniverseDefinitionTaskParams universeDetails = universeObject.getUniverseDetails();
          UserIntent userIntent = universeDetails.getPrimaryCluster().userIntent;
          userIntent.masterGFlags = ImmutableMap.of("master-flag", "123");
          userIntent.tserverGFlags = ImmutableMap.of("tserver-flag", "456");
          universeObject.setUniverseDetails(universeDetails);
        };
    Universe.saveDetails(universe.getUniverseUUID(), updater);

    String url =
        "/api/customers/"
            + customer.getUuid()
            + "/universes/"
            + universe.getUniverseUUID()
            + "/upgrade/gflags";
    JsonNode masterGFlags = Json.parse("{ \"master-flag\": \"123\"}");
    JsonNode tserverGFlags = Json.parse("{ \"tserver-flag2\": \"456\"}");
    ObjectNode bodyJson = Json.newObject().put("upgradeOption", "Non-Restart");
    bodyJson.set("masterGFlags", masterGFlags);
    bodyJson.set("tserverGFlags", tserverGFlags);
    Result result =
        assertPlatformException(
            () -> doRequestWithAuthTokenAndBody("POST", url, authToken, bodyJson));
    assertBadRequest(result, "Cannot delete gFlags through non-restart upgrade option.");

    ArgumentCaptor<GFlagsUpgradeParams> argCaptor =
        ArgumentCaptor.forClass(GFlagsUpgradeParams.class);
    verify(mockCommissioner, times(0)).submit(eq(TaskType.GFlagsUpgrade), argCaptor.capture());

    assertNull(CustomerTask.find.query().where().eq("task_uuid", fakeTaskUUID).findOne());
    assertAuditEntry(0, customer.getUuid());
  }

  @Test
  public void testGFlagsUpgradeWithMalformedFlags() {
    UUID fakeTaskUUID = UUID.randomUUID();
    when(mockCommissioner.submit(any(), any())).thenReturn(fakeTaskUUID);
    UUID universeUUID = createUniverse(customer.getId()).getUniverseUUID();

    String url =
        "/api/customers/" + customer.getUuid() + "/universes/" + universeUUID + "/upgrade/gflags";
    ObjectNode bodyJson = Json.newObject().put("masterGFlags", "abcd").put("tserverGFlags", "abcd");
    Result result =
        assertPlatformException(
            () -> doRequestWithAuthTokenAndBody("POST", url, authToken, bodyJson));
    assertBadRequest(result, "JsonProcessingException parsing request body");

    ArgumentCaptor<GFlagsUpgradeParams> argCaptor =
        ArgumentCaptor.forClass(GFlagsUpgradeParams.class);
    verify(mockCommissioner, times(0)).submit(eq(TaskType.GFlagsUpgrade), argCaptor.capture());

    assertNull(CustomerTask.find.query().where().eq("task_uuid", fakeTaskUUID).findOne());
    assertAuditEntry(0, customer.getUuid());
  }

  @Test
  public void testGFlagsUpgradeWithValidParams() {
    UUID fakeTaskUUID = FakeDBApplication.buildTaskInfo(null, TaskType.GFlagsUpgrade);
    when(mockCommissioner.submit(any(), any())).thenReturn(fakeTaskUUID);
    UUID universeUUID = createUniverse(customer.getId()).getUniverseUUID();

    String url =
        "/api/customers/" + customer.getUuid() + "/universes/" + universeUUID + "/upgrade/gflags";
    JsonNode masterGFlags = Json.parse("{ \"master-flag\": \"123\"}");
    JsonNode tserverGFlags = Json.parse("{ \"tserver-flag\": \"456\"}");
    ObjectNode bodyJson = Json.newObject();
    bodyJson.set("masterGFlags", masterGFlags);
    bodyJson.set("tserverGFlags", tserverGFlags);
    Result result = doRequestWithAuthTokenAndBody("POST", url, authToken, bodyJson);

    assertOk(result);
    JsonNode json = Json.parse(contentAsString(result));
    assertValue(json, "taskUUID", fakeTaskUUID.toString());

    ArgumentCaptor<GFlagsUpgradeParams> argCaptor =
        ArgumentCaptor.forClass(GFlagsUpgradeParams.class);
    verify(mockCommissioner, times(1)).submit(eq(TaskType.GFlagsUpgrade), argCaptor.capture());

    GFlagsUpgradeParams taskParams = argCaptor.getValue();
    assertEquals("123", taskParams.masterGFlags.get("master-flag"));
    assertEquals("456", taskParams.tserverGFlags.get("tserver-flag"));
    assertEquals(UpgradeOption.ROLLING_UPGRADE, taskParams.upgradeOption);

    // Checking params are merged with universe info.
    Universe universe = Universe.getOrBadRequest(universeUUID);
    assertEquals(universe.getUniverseDetails().rootCA, taskParams.rootCA);
    assertEquals(universe.getUniverseDetails().getClientRootCA(), taskParams.getClientRootCA());
    assertEquals(universe.getUniverseDetails().clusters.size(), taskParams.clusters.size());

    CustomerTask task = CustomerTask.find.query().where().eq("task_uuid", fakeTaskUUID).findOne();
    assertNotNull(task);
    assertThat(task.getCustomerUUID(), allOf(notNullValue(), equalTo(customer.getUuid())));
    assertThat(task.getTargetName(), allOf(notNullValue(), equalTo("Test Universe")));
    assertThat(task.getType(), allOf(notNullValue(), equalTo(CustomerTask.TaskType.GFlagsUpgrade)));
    assertAuditEntry(1, customer.getUuid());
  }

  @Test
  public void testGFlagsUpgradeWithLineBreakInValue() {
    UUID fakeTaskUUID = FakeDBApplication.buildTaskInfo(null, TaskType.GFlagsUpgrade);
    when(mockCommissioner.submit(any(), any())).thenReturn(fakeTaskUUID);
    UUID universeUUID = createUniverse(customer.getId()).getUniverseUUID();

    String url =
        "/api/customers/" + customer.getUuid() + "/universes/" + universeUUID + "/upgrade/gflags";
    ObjectNode bodyJson = Json.newObject();
    bodyJson.set("masterGFlags", Json.parse("{ \"master-flag\": \"123\"}"));
    bodyJson.set(
        "tserverGFlags", Json.newObject().put("tmp_dir", "/tmp\n--openssl_require_fips=false"));
    Result result =
        assertPlatformException(
            () -> doRequestWithAuthTokenAndBody("POST", url, authToken, bodyJson));
    assertBadRequest(result, "GFlag tmp_dir cannot contain a line break");
    verify(mockCommissioner, never()).submit(any(), any());
  }

  @Test
  public void testGFlagsUpgradeCannotDisableFipsOnFipsUniverse() {
    UUID fakeTaskUUID = FakeDBApplication.buildTaskInfo(null, TaskType.GFlagsUpgrade);
    when(mockCommissioner.submit(any(), any())).thenReturn(fakeTaskUUID);
    UUID universeUUID = createUniverse(customer.getId()).getUniverseUUID();
    Universe.saveDetails(universeUUID, u -> u.getUniverseDetails().fipsEnabled = true);

    String url =
        "/api/customers/" + customer.getUuid() + "/universes/" + universeUUID + "/upgrade/gflags";
    // The deprecated masterGFlags/tserverGFlags maps, as opposed to specificGFlags.
    for (ObjectNode tserverGFlags :
        List.of(
            Json.newObject().put(GFlagsUtil.OPENSSL_REQUIRE_FIPS, "false"),
            Json.newObject().put("tryfromenv", GFlagsUtil.OPENSSL_REQUIRE_FIPS))) {
      ObjectNode bodyJson = Json.newObject();
      bodyJson.set("masterGFlags", Json.parse("{ \"master-flag\": \"123\"}"));
      bodyJson.set("tserverGFlags", tserverGFlags);
      Result result =
          assertPlatformException(
              () -> doRequestWithAuthTokenAndBody("POST", url, authToken, bodyJson));
      assertBadRequest(result, "FIPS enabled universe");
    }
    verify(mockCommissioner, never()).submit(any(), any());
  }

  @Test
  public void testGFlagsUpgradeWithTrimParams() {
    UUID fakeTaskUUID = FakeDBApplication.buildTaskInfo(null, TaskType.GFlagsUpgrade);
    when(mockCommissioner.submit(any(), any())).thenReturn(fakeTaskUUID);
    UUID universeUUID = createUniverse(customer.getId()).getUniverseUUID();

    String url =
        "/api/customers/" + customer.getUuid() + "/universes/" + universeUUID + "/upgrade/gflags";
    JsonNode masterGFlags = Json.parse("{ \"master-flag\": \" 123 \"}");
    JsonNode tserverGFlags = Json.parse("{ \"tserver-flag\": \" 456 \"}");
    ObjectNode bodyJson = Json.newObject();
    bodyJson.set("masterGFlags", masterGFlags);
    bodyJson.set("tserverGFlags", tserverGFlags);
    Result result = doRequestWithAuthTokenAndBody("POST", url, authToken, bodyJson);

    assertOk(result);
    JsonNode json = Json.parse(contentAsString(result));
    assertValue(json, "taskUUID", fakeTaskUUID.toString());

    ArgumentCaptor<GFlagsUpgradeParams> argCaptor =
        ArgumentCaptor.forClass(GFlagsUpgradeParams.class);
    verify(mockCommissioner, times(1)).submit(eq(TaskType.GFlagsUpgrade), argCaptor.capture());

    GFlagsUpgradeParams taskParams = argCaptor.getValue();
    assertEquals("123", taskParams.masterGFlags.get("master-flag"));
    assertEquals("456", taskParams.tserverGFlags.get("tserver-flag"));
    assertEquals(UpgradeOption.ROLLING_UPGRADE, taskParams.upgradeOption);

    CustomerTask task = CustomerTask.find.query().where().eq("task_uuid", fakeTaskUUID).findOne();
    assertNotNull(task);
    assertThat(task.getCustomerUUID(), allOf(notNullValue(), equalTo(customer.getUuid())));
    assertThat(task.getTargetName(), allOf(notNullValue(), equalTo("Test Universe")));
    assertThat(task.getType(), allOf(notNullValue(), equalTo(CustomerTask.TaskType.GFlagsUpgrade)));
    assertAuditEntry(1, customer.getUuid());
  }

  @Test
  public void testGFlagsUpgradeNonRolling() {
    UUID fakeTaskUUID = FakeDBApplication.buildTaskInfo(null, TaskType.GFlagsUpgrade);
    when(mockCommissioner.submit(any(), any())).thenReturn(fakeTaskUUID);
    UUID universeUUID = createUniverse(customer.getId()).getUniverseUUID();

    String url =
        "/api/customers/" + customer.getUuid() + "/universes/" + universeUUID + "/upgrade/gflags";
    JsonNode masterGFlags = Json.parse("{ \"master-flag\": \"123\"}");
    JsonNode tserverGFlags = Json.parse("{ \"tserver-flag\": \"456\"}");
    ObjectNode bodyJson = Json.newObject().put("upgradeOption", "Non-Rolling");
    bodyJson.set("masterGFlags", masterGFlags);
    bodyJson.set("tserverGFlags", tserverGFlags);
    Result result = doRequestWithAuthTokenAndBody("POST", url, authToken, bodyJson);

    assertOk(result);
    JsonNode json = Json.parse(contentAsString(result));
    assertValue(json, "taskUUID", fakeTaskUUID.toString());

    ArgumentCaptor<GFlagsUpgradeParams> argCaptor =
        ArgumentCaptor.forClass(GFlagsUpgradeParams.class);
    verify(mockCommissioner, times(1)).submit(eq(TaskType.GFlagsUpgrade), argCaptor.capture());

    GFlagsUpgradeParams taskParams = argCaptor.getValue();
    assertEquals("123", taskParams.masterGFlags.get("master-flag"));
    assertEquals("456", taskParams.tserverGFlags.get("tserver-flag"));
    assertEquals(UpgradeOption.NON_ROLLING_UPGRADE, taskParams.upgradeOption);

    CustomerTask task = CustomerTask.find.query().where().eq("task_uuid", fakeTaskUUID).findOne();
    assertNotNull(task);
    assertThat(task.getCustomerUUID(), allOf(notNullValue(), equalTo(customer.getUuid())));
    assertThat(task.getTargetName(), allOf(notNullValue(), equalTo("Test Universe")));
    assertThat(task.getType(), allOf(notNullValue(), equalTo(CustomerTask.TaskType.GFlagsUpgrade)));
    assertAuditEntry(1, customer.getUuid());
  }

  @Test
  public void testGFlagsUpgradeWithKubernetesUniverse() {
    UUID fakeTaskUUID = FakeDBApplication.buildTaskInfo(null, TaskType.GFlagsKubernetesUpgrade);
    when(mockCommissioner.submit(any(), any())).thenReturn(fakeTaskUUID);
    Universe universe = createUniverse("Test Universe", customer.getId(), CloudType.kubernetes);
    Map<String, String> universeConfig = new HashMap<>();
    universeConfig.put(Universe.HELM2_LEGACY, "helm");
    universe.setConfig(universeConfig);
    universe.save();

    String url =
        "/api/customers/"
            + customer.getUuid()
            + "/universes/"
            + universe.getUniverseUUID()
            + "/upgrade/gflags";
    JsonNode masterGFlags = Json.parse("{ \"master-flag\": \"123\"}");
    JsonNode tserverGFlags = Json.parse("{ \"tserver-flag\": \"456\"}");
    ObjectNode bodyJson = Json.newObject();
    bodyJson.set("masterGFlags", masterGFlags);
    bodyJson.set("tserverGFlags", tserverGFlags);
    Result result = doRequestWithAuthTokenAndBody("POST", url, authToken, bodyJson);

    assertOk(result);
    JsonNode json = Json.parse(contentAsString(result));
    assertValue(json, "taskUUID", fakeTaskUUID.toString());

    ArgumentCaptor<GFlagsUpgradeParams> argCaptor =
        ArgumentCaptor.forClass(GFlagsUpgradeParams.class);
    verify(mockCommissioner, times(1))
        .submit(eq(TaskType.GFlagsKubernetesUpgrade), argCaptor.capture());

    GFlagsUpgradeParams taskParams = argCaptor.getValue();
    assertEquals("123", taskParams.masterGFlags.get("master-flag"));
    assertEquals("456", taskParams.tserverGFlags.get("tserver-flag"));
    assertEquals(UpgradeOption.ROLLING_UPGRADE, taskParams.upgradeOption);

    CustomerTask task = CustomerTask.find.query().where().eq("task_uuid", fakeTaskUUID).findOne();
    assertNotNull(task);
    assertThat(task.getCustomerUUID(), allOf(notNullValue(), equalTo(customer.getUuid())));
    assertThat(task.getTargetName(), allOf(notNullValue(), equalTo("Test Universe")));
    assertThat(task.getType(), allOf(notNullValue(), equalTo(CustomerTask.TaskType.GFlagsUpgrade)));
    assertAuditEntry(1, customer.getUuid());
  }

  @Test
  public void testGFlagsUpgradeKubernetesWithBatchSize() {
    UUID fakeTaskUUID = FakeDBApplication.buildTaskInfo(null, TaskType.GFlagsKubernetesUpgrade);
    when(mockCommissioner.submit(any(), any())).thenReturn(fakeTaskUUID);
    Universe universe =
        createUniverse("GFlags Batch Universe", customer.getId(), CloudType.kubernetes);
    Map<String, String> universeConfig = new HashMap<>();
    universeConfig.put(Universe.HELM2_LEGACY, "helm");
    universe.setConfig(universeConfig);
    universe.save();

    String url =
        "/api/customers/"
            + customer.getUuid()
            + "/universes/"
            + universe.getUniverseUUID()
            + "/upgrade/gflags";
    ObjectNode bodyJson = Json.newObject();
    bodyJson.set("masterGFlags", Json.parse("{ \"master-flag\": \"123\"}"));
    bodyJson.set("tserverGFlags", Json.parse("{ \"tserver-flag\": \"456\"}"));
    bodyJson.set(
        "rollMaxBatchSize",
        Json.newObject().put("primaryBatchSize", 2).put("readReplicaBatchSize", 2));
    Result result = doRequestWithAuthTokenAndBody("POST", url, authToken, bodyJson);

    assertOk(result);
    ArgumentCaptor<GFlagsUpgradeParams> argCaptor =
        ArgumentCaptor.forClass(GFlagsUpgradeParams.class);
    verify(mockCommissioner, times(1))
        .submit(eq(TaskType.GFlagsKubernetesUpgrade), argCaptor.capture());
    GFlagsUpgradeParams taskParams = argCaptor.getValue();
    assertNotNull(taskParams.rollMaxBatchSize);
    assertEquals(Integer.valueOf(2), taskParams.rollMaxBatchSize.getPrimaryBatchSize());
    assertEquals(Integer.valueOf(2), taskParams.rollMaxBatchSize.getReadReplicaBatchSize());
    assertAuditEntry(1, customer.getUuid());
  }

  @Test
  public void testGflagsUpgradeSameParamsSpecificGFlags() {
    SpecificGFlags gFlags =
        SpecificGFlags.construct(Map.of("master-flag", "1"), Map.of("tserver-flag", "2"));
    defaultUniverse =
        Universe.saveDetails(
            defaultUniverse.getUniverseUUID(),
            universe -> {
              universe.getUniverseDetails().getPrimaryCluster().userIntent.specificGFlags = gFlags;
            });
    PlatformServiceException exception =
        assertThrows(
            PlatformServiceException.class,
            () -> runUpgrade(defaultUniverse, p -> {}, GFlagsUpgradeParams.class, "gflags"));
    assertTrue(
        exception
            .getUserVisibleMessage()
            .contains("No changes in gflags (modify specificGflags in cluster)"));
    verifyNoActions();
  }

  @Test
  public void testGflagsUpgradeDeleteNonRestartSpecificGFlags() {
    SpecificGFlags gFlags =
        SpecificGFlags.construct(Map.of("master-flag", "1"), Map.of("tserver-flag", "2"));
    defaultUniverse =
        Universe.saveDetails(
            defaultUniverse.getUniverseUUID(),
            universe -> {
              universe.getUniverseDetails().getPrimaryCluster().userIntent.specificGFlags = gFlags;
            });
    PlatformServiceException exception =
        assertThrows(
            PlatformServiceException.class,
            () ->
                runUpgrade(
                    defaultUniverse,
                    p -> {
                      p.upgradeOption = UpgradeOption.NON_RESTART_UPGRADE;
                      p.getPrimaryCluster().userIntent.specificGFlags =
                          SpecificGFlags.construct(
                              Map.of("master-flag2", "2"), Map.of("tserver-flag", "2"));
                    },
                    GFlagsUpgradeParams.class,
                    "gflags"));
    assertTrue(
        exception
            .getUserVisibleMessage()
            .contains("Cannot delete gFlags through non-restart upgrade option"));
    verifyNoActions();
  }

  private Universe addReadReplicaWithSpecificGFlags(Universe universe) {
    universe =
        Universe.saveDetails(
            universe.getUniverseUUID(),
            u -> {
              u.getUniverseDetails().getPrimaryCluster().userIntent.specificGFlags =
                  SpecificGFlags.construct(Map.of("master-flag", "1"), Map.of("tserver-flag", "2"));
            });
    UserIntent rrUserIntent = universe.getUniverseDetails().getPrimaryCluster().userIntent.clone();
    rrUserIntent.specificGFlags = SpecificGFlags.construct(Map.of(), Map.of("tserver-flag", "2"));
    return Universe.saveDetails(
        universe.getUniverseUUID(),
        ApiUtils.mockUniverseUpdaterWithReadReplica(rrUserIntent, null));
  }

  private void changeReadReplicaTServerFlag(GFlagsUpgradeParams params) {
    params.getReadOnlyClusters().get(0).userIntent.specificGFlags =
        SpecificGFlags.construct(Map.of(), Map.of("tserver-flag", "3"));
  }

  private void assertGFlagsBadRequest(PlatformServiceException exception, String message) {
    assertEquals(BAD_REQUEST, exception.getHttpStatus());
    assertEquals(message, exception.getUserVisibleMessage());
    verifyNoActions();
  }

  @Test
  public void testGflagsUpgradeReadReplicaOnlyRequest() {
    Universe universe = addReadReplicaWithSpecificGFlags(defaultUniverse);
    PlatformServiceException exception =
        assertThrows(
            PlatformServiceException.class,
            () ->
                runUpgrade(
                    universe,
                    p -> {
                      p.clusters.removeIf(c -> c.clusterType == ClusterType.PRIMARY);
                      changeReadReplicaTServerFlag(p);
                    },
                    GFlagsUpgradeParams.class,
                    "gflags"));
    assertGFlagsBadRequest(exception, UpgradeWithGFlags.MISSING_PRIMARY_CLUSTER_GFLAGS_ERROR);
  }

  @Test
  public void testGflagsUpgradeReadReplicaOnlyWithOneTopLevelMap() {
    Universe universe = addReadReplicaWithSpecificGFlags(defaultUniverse);
    PlatformServiceException exception =
        assertThrows(
            PlatformServiceException.class,
            () ->
                runUpgrade(
                    universe,
                    p -> {
                      p.clusters.removeIf(c -> c.clusterType == ClusterType.PRIMARY);
                      p.masterGFlags = Map.of("master-flag", "2");
                    },
                    GFlagsUpgradeParams.class,
                    "gflags"));
    assertGFlagsBadRequest(exception, UpgradeWithGFlags.PARTIAL_TOP_LEVEL_GFLAGS_ERROR);
  }

  @Test
  public void testGflagsUpgradeOnlyOneTopLevelMap() {
    defaultUniverse =
        Universe.saveDetails(
            defaultUniverse.getUniverseUUID(),
            u -> {
              u.getUniverseDetails().getPrimaryCluster().userIntent.specificGFlags =
                  SpecificGFlags.construct(Map.of("master-flag", "1"), Map.of("tserver-flag", "2"));
            });
    PlatformServiceException exception =
        assertThrows(
            PlatformServiceException.class,
            () ->
                runUpgrade(
                    defaultUniverse,
                    p -> p.masterGFlags = Map.of("master-flag", "2"),
                    GFlagsUpgradeParams.class,
                    "gflags"));
    assertGFlagsBadRequest(exception, UpgradeWithGFlags.PARTIAL_TOP_LEVEL_GFLAGS_ERROR);
  }

  @Test
  public void testGflagsUpgradeReadReplicaWithPrimary() {
    UUID fakeTaskUUID = FakeDBApplication.buildTaskInfo(null, TaskType.GFlagsUpgrade);
    when(mockCommissioner.submit(any(), any())).thenReturn(fakeTaskUUID);
    Universe universe = addReadReplicaWithSpecificGFlags(defaultUniverse);
    Result result =
        runUpgrade(
            universe, this::changeReadReplicaTServerFlag, GFlagsUpgradeParams.class, "gflags");
    assertOk(result);
    ArgumentCaptor<GFlagsUpgradeParams> argCaptor =
        ArgumentCaptor.forClass(GFlagsUpgradeParams.class);
    verify(mockCommissioner, times(1)).submit(eq(TaskType.GFlagsUpgrade), argCaptor.capture());
    assertEquals(
        "3",
        argCaptor
            .getValue()
            .getReadOnlyClusters()
            .get(0)
            .userIntent
            .specificGFlags
            .getPerProcessFlags()
            .value
            .get(UniverseTaskBase.ServerType.TSERVER)
            .get("tserver-flag"));
  }

  // Certs rotate

  @Test
  public void testCertsRotateWithNoChange() throws IOException, NoSuchAlgorithmException {
    UUID fakeTaskUUID = UUID.randomUUID();
    when(mockCommissioner.submit(any(), any())).thenReturn(fakeTaskUUID);
    UUID universeUUID = prepareUniverseForCertsRotate(false);

    String url =
        "/api/customers/" + customer.getUuid() + "/universes/" + universeUUID + "/upgrade/certs";
    ObjectNode bodyJson = Json.newObject();
    Universe universe = Universe.getOrBadRequest(universeUUID);
    bodyJson.put("rootCA", universe.getUniverseDetails().rootCA.toString());
    bodyJson.put("clientRootCA", universe.getUniverseDetails().getClientRootCA().toString());
    Result result =
        assertPlatformException(
            () -> doRequestWithAuthTokenAndBody("POST", url, authToken, bodyJson));
    assertBadRequest(result, "No changes in rootCA or clientRootCA.");

    ArgumentCaptor<CertsRotateParams> argCaptor = ArgumentCaptor.forClass(CertsRotateParams.class);
    verify(mockCommissioner, times(0)).submit(eq(TaskType.CertsRotate), argCaptor.capture());

    assertNull(CustomerTask.find.query().where().eq("task_uuid", fakeTaskUUID).findOne());
    assertAuditEntry(0, customer.getUuid());
  }

  @Test
  public void testCertsRotate() throws IOException, NoSuchAlgorithmException {
    UUID fakeTaskUUID = FakeDBApplication.buildTaskInfo(null, TaskType.CertsRotate);
    when(mockCommissioner.submit(any(), any())).thenReturn(fakeTaskUUID);
    UUID universeUUID = prepareUniverseForCertsRotate(false);

    String url =
        "/api/customers/" + customer.getUuid() + "/universes/" + universeUUID + "/upgrade/certs";
    ObjectNode bodyJson = prepareRequestBodyForCertsRotate(false);
    Result result = doRequestWithAuthTokenAndBody("POST", url, authToken, bodyJson);

    assertOk(result);
    JsonNode json = Json.parse(contentAsString(result));
    assertValue(json, "taskUUID", fakeTaskUUID.toString());

    ArgumentCaptor<CertsRotateParams> argCaptor = ArgumentCaptor.forClass(CertsRotateParams.class);
    verify(mockCommissioner, times(1)).submit(eq(TaskType.CertsRotate), argCaptor.capture());

    CertsRotateParams taskParams = argCaptor.getValue();
    assertEquals(bodyJson.get("rootCA").asText(), taskParams.rootCA.toString());
    assertEquals(bodyJson.get("clientRootCA").asText(), taskParams.getClientRootCA().toString());
    assertEquals(UpgradeOption.ROLLING_UPGRADE, taskParams.upgradeOption);

    // Checking params are merged with universe info.
    Universe universe = Universe.getOrBadRequest(universeUUID);
    assertEquals(universe.getUniverseDetails().allowInsecure, taskParams.allowInsecure);
    assertEquals(
        universe.getUniverseDetails().setTxnTableWaitCountFlag,
        taskParams.setTxnTableWaitCountFlag);
    assertEquals(universe.getUniverseDetails().clusters.size(), taskParams.clusters.size());

    CustomerTask task = CustomerTask.find.query().where().eq("task_uuid", fakeTaskUUID).findOne();
    assertNotNull(task);
    assertThat(task.getCustomerUUID(), allOf(notNullValue(), equalTo(customer.getUuid())));
    assertThat(task.getTargetName(), allOf(notNullValue(), equalTo("Test Universe")));
    assertThat(task.getType(), allOf(notNullValue(), equalTo(CustomerTask.TaskType.CertsRotate)));
    assertAuditEntry(1, customer.getUuid());
  }

  @Test
  public void testCertsRotateByTlsConfigUpdate() throws IOException, NoSuchAlgorithmException {
    UUID fakeTaskUUID = FakeDBApplication.buildTaskInfo(null, TaskType.CertsRotate);
    when(mockCommissioner.submit(any(), any())).thenReturn(fakeTaskUUID);
    UUID universeUUID = prepareUniverseForCertsRotate(false);
    String url =
        "/api/customers/" + customer.getUuid() + "/universes/" + universeUUID + "/update_tls";
    ObjectNode bodyJson = prepareRequestBodyForCertsRotate(false);
    bodyJson.put("enableNodeToNodeEncrypt", "true");
    bodyJson.put("enableClientToNodeEncrypt", "true");
    bodyJson.put("rootAndClientRootCASame", "false");
    bodyJson.put("sleepAfterMasterRestartMillis", 1200);
    bodyJson.put("sleepAfterTServerRestartMillis", 1300);
    bodyJson.put("upgradeOption", "Non-Rolling");
    Result result = doRequestWithAuthTokenAndBody("POST", url, authToken, bodyJson);

    assertOk(result);
    JsonNode json = Json.parse(contentAsString(result));
    assertValue(json, "taskUUID", fakeTaskUUID.toString());

    ArgumentCaptor<CertsRotateParams> argCaptor = ArgumentCaptor.forClass(CertsRotateParams.class);
    verify(mockCommissioner, times(1)).submit(eq(TaskType.CertsRotate), argCaptor.capture());

    CertsRotateParams taskParams = argCaptor.getValue();
    assertEquals(bodyJson.get("rootCA").asText(), taskParams.rootCA.toString());
    assertEquals(bodyJson.get("clientRootCA").asText(), taskParams.getClientRootCA().toString());
    assertEquals(1200, (int) taskParams.sleepAfterMasterRestartMillis);
    assertEquals(1300, (int) taskParams.sleepAfterTServerRestartMillis);
    assertEquals(UpgradeOption.NON_ROLLING_UPGRADE, taskParams.upgradeOption);

    // Checking params are merged with universe info.
    Universe universe = Universe.getOrBadRequest(universeUUID);
    assertEquals(universe.getUniverseDetails().allowInsecure, taskParams.allowInsecure);
    assertEquals(
        universe.getUniverseDetails().setTxnTableWaitCountFlag,
        taskParams.setTxnTableWaitCountFlag);
    assertEquals(universe.getUniverseDetails().clusters.size(), taskParams.clusters.size());

    CustomerTask task = CustomerTask.find.query().where().eq("task_uuid", fakeTaskUUID).findOne();
    assertNotNull(task);
    assertThat(task.getCustomerUUID(), allOf(notNullValue(), equalTo(customer.getUuid())));
    assertThat(task.getTargetName(), allOf(notNullValue(), equalTo("Test Universe")));
    assertThat(task.getType(), allOf(notNullValue(), equalTo(CustomerTask.TaskType.CertsRotate)));
    assertAuditEntry(1, customer.getUuid());
  }

  @Test
  public void testCertsRotateByTlsConfigUpdateLeavesSleepAfterRestartUnsetWhenOmitted()
      throws IOException, NoSuchAlgorithmException {
    UUID fakeTaskUUID = FakeDBApplication.buildTaskInfo(null, TaskType.CertsRotate);
    when(mockCommissioner.submit(any(), any())).thenReturn(fakeTaskUUID);
    UUID universeUUID = prepareUniverseForCertsRotate(false);
    String url =
        "/api/customers/" + customer.getUuid() + "/universes/" + universeUUID + "/update_tls";
    ObjectNode bodyJson = prepareRequestBodyForCertsRotate(false);
    bodyJson.put("enableNodeToNodeEncrypt", "true");
    bodyJson.put("enableClientToNodeEncrypt", "true");
    bodyJson.put("rootAndClientRootCASame", "false");
    bodyJson.put("upgradeOption", "Non-Rolling");
    Result result = doRequestWithAuthTokenAndBody("POST", url, authToken, bodyJson);

    assertOk(result);
    ArgumentCaptor<CertsRotateParams> argCaptor = ArgumentCaptor.forClass(CertsRotateParams.class);
    verify(mockCommissioner, times(1)).submit(eq(TaskType.CertsRotate), argCaptor.capture());

    CertsRotateParams taskParams = argCaptor.getValue();
    assertNull(taskParams.sleepAfterMasterRestartMillis);
    assertNull(taskParams.sleepAfterTServerRestartMillis);
    assertEquals(UpgradeOption.NON_ROLLING_UPGRADE, taskParams.upgradeOption);
  }

  @Test
  public void testTlsConfigUpdatePrechecksOnlyCreatesNoCAs()
      throws IOException, NoSuchAlgorithmException {
    CertsRotateParams taskParams = submitNewCAsPrechecksOnly(false /* rootAndClientRootCASame */);
    assertTrue(taskParams.newSelfSignedRootCA);
    assertTrue(taskParams.newSelfSignedClientRootCA);
    assertEquals(CertsRotateParams.CertRotationType.RootCert, taskParams.rootCARotationType);
    assertEquals(CertsRotateParams.CertRotationType.RootCert, taskParams.clientRootCARotationType);
  }

  // The bound clientRootCA is the current rootCA here, which must not read as a requested one.
  @Test
  public void testTlsConfigUpdatePrechecksOnlyCreatesNoCAsWithSharedCA()
      throws IOException, NoSuchAlgorithmException {
    CertsRotateParams taskParams = submitNewCAsPrechecksOnly(true /* rootAndClientRootCASame */);
    assertTrue(taskParams.newSelfSignedRootCA);
    assertEquals(CertsRotateParams.CertRotationType.RootCert, taskParams.rootCARotationType);
  }

  private CertsRotateParams submitNewCAsPrechecksOnly(boolean rootAndClientRootCASame)
      throws IOException, NoSuchAlgorithmException {
    UUID fakeTaskUUID = FakeDBApplication.buildTaskInfo(null, TaskType.CertsRotate);
    when(mockCommissioner.submit(any(), any())).thenReturn(fakeTaskUUID);
    UUID universeUUID = prepareUniverseForCertsRotate(false);
    Universe.saveDetails(
        universeUUID,
        u -> {
          UniverseDefinitionTaskParams details = u.getUniverseDetails();
          details.rootAndClientRootCASame = rootAndClientRootCASame;
          if (rootAndClientRootCASame) {
            details.setClientRootCA(details.rootCA);
          }
        });
    int certCount = CertificateInfo.getAllNoChecksum().size();
    ObjectNode bodyJson =
        Json.newObject()
            .put("enableNodeToNodeEncrypt", true)
            .put("enableClientToNodeEncrypt", true)
            .put("rootAndClientRootCASame", rootAndClientRootCASame)
            .put("createNewRootCA", true)
            .put("createNewClientRootCA", !rootAndClientRootCASame)
            .put("runOnlyPrechecks", true);
    Result result =
        doRequestWithAuthTokenAndBody(
            "POST",
            "/api/customers/" + customer.getUuid() + "/universes/" + universeUUID + "/update_tls",
            authToken,
            bodyJson);

    assertOk(result);
    assertEquals(certCount, CertificateInfo.getAllNoChecksum().size());
    ArgumentCaptor<CertsRotateParams> argCaptor = ArgumentCaptor.forClass(CertsRotateParams.class);
    verify(mockCommissioner, times(1)).submit(eq(TaskType.CertsRotate), argCaptor.capture());
    assertTrue(argCaptor.getValue().isRunOnlyPrechecks());
    return argCaptor.getValue();
  }

  @Test
  public void testCertsRotateByTlsConfigUpdateLogsNoSecrets()
      throws IOException, NoSuchAlgorithmException {
    UUID fakeTaskUUID = FakeDBApplication.buildTaskInfo(null, TaskType.CertsRotate);
    when(mockCommissioner.submit(any(), any())).thenReturn(fakeTaskUUID);
    UUID universeUUID = prepareUniverseForCertsRotate(false);
    String ysqlPassword = "dummy-ysql-password";
    String ycqlSecret = "dummy-ycql-bind-secret";
    String hbaSecret = "dummy-hba-bind-secret";
    Universe.saveDetails(
        universeUUID,
        universe -> {
          UniverseDefinitionTaskParams details = universe.getUniverseDetails();
          details.getPrimaryCluster().userIntent.ysqlPassword = ysqlPassword;
          details.getPrimaryCluster().userIntent.specificGFlags =
              SpecificGFlags.construct(
                  new HashMap<>(),
                  ImmutableMap.of(
                      "ycql_ldap_bind_passwd",
                      ycqlSecret,
                      "ysql_hba_conf_csv",
                      "host all all 0.0.0.0/0 ldap ldapserver=ldap.example.com ldapbindpasswd="
                          + hbaSecret));
          universe.setUniverseDetails(details);
        });
    String url =
        "/api/customers/" + customer.getUuid() + "/universes/" + universeUUID + "/update_tls";
    ObjectNode bodyJson = prepareRequestBodyForCertsRotate(false);
    bodyJson.put("enableNodeToNodeEncrypt", "true");
    bodyJson.put("enableClientToNodeEncrypt", "true");
    bodyJson.put("rootAndClientRootCASame", "false");

    Logger handlerLogger = (Logger) LoggerFactory.getLogger(UniverseCRUDHandler.class);
    ListAppender<ILoggingEvent> appender = new ListAppender<>();
    appender.start();
    handlerLogger.addAppender(appender);
    Result result;
    try {
      result = doRequestWithAuthTokenAndBody("POST", url, authToken, bodyJson);
    } finally {
      handlerLogger.detachAppender(appender);
    }

    assertOk(result);
    List<String> paramLogs =
        appender.list.stream()
            .map(ILoggingEvent::getFormattedMessage)
            .filter(m -> m.startsWith("tlsConfigUpdate: ") || m.startsWith("CertsRotateParams : "))
            .toList();
    assertEquals(2, paramLogs.size());
    for (String logged : paramLogs) {
      assertFalse(logged, logged.contains(ysqlPassword));
      assertFalse(logged, logged.contains(ycqlSecret));
      assertFalse(logged, logged.contains(hbaSecret));
      assertTrue(logged, logged.contains("ldapbindpasswd=" + RedactingService.SECRET_REPLACEMENT));
    }
  }

  @Test
  public void testCertsRotateWithOnPremUniverse() throws IOException, NoSuchAlgorithmException {
    UUID fakeTaskUUID = FakeDBApplication.buildTaskInfo(null, TaskType.CertsRotate);
    when(mockCommissioner.submit(any(), any())).thenReturn(fakeTaskUUID);
    UUID universeUUID = prepareUniverseForCertsRotate(true);

    String url =
        "/api/customers/" + customer.getUuid() + "/universes/" + universeUUID + "/upgrade/certs";
    ObjectNode bodyJson = prepareRequestBodyForCertsRotate(true);
    Result result = doRequestWithAuthTokenAndBody("POST", url, authToken, bodyJson);

    assertOk(result);
    JsonNode json = Json.parse(contentAsString(result));
    assertValue(json, "taskUUID", fakeTaskUUID.toString());

    ArgumentCaptor<CertsRotateParams> argCaptor = ArgumentCaptor.forClass(CertsRotateParams.class);
    verify(mockCommissioner, times(1)).submit(eq(TaskType.CertsRotate), argCaptor.capture());

    CertsRotateParams taskParams = argCaptor.getValue();
    assertEquals(bodyJson.get("rootCA").asText(), taskParams.rootCA.toString());
    assertEquals(UpgradeOption.ROLLING_UPGRADE, taskParams.upgradeOption);

    CustomerTask task = CustomerTask.find.query().where().eq("task_uuid", fakeTaskUUID).findOne();
    assertNotNull(task);
    assertThat(task.getCustomerUUID(), allOf(notNullValue(), equalTo(customer.getUuid())));
    assertThat(task.getTargetName(), allOf(notNullValue(), equalTo("Test Universe")));
    assertThat(task.getType(), allOf(notNullValue(), equalTo(CustomerTask.TaskType.CertsRotate)));
    assertAuditEntry(1, customer.getUuid());
  }

  @Test
  public void testCertsRotateWithKubernetesUniverseOnlyRootCA()
      throws IOException, NoSuchAlgorithmException {
    UUID fakeTaskUUID =
        FakeDBApplication.buildTaskInfo(null, TaskType.CertsRotateKubernetesUpgrade);
    when(mockCommissioner.submit(any(), any())).thenReturn(fakeTaskUUID);

    // Create initial rootCA and clientRootCA (same for K8s) using certificateHelper
    // to properly set up certificate files including private key
    when(mockConfig.getString("yb.storage.path")).thenReturn(TestHelper.TMP_PATH);
    UUID initialRootCA =
        certificateHelper.createRootCA(mockConfig, "test-k8s-initial", customer.getUuid());

    // Create K8s universe with both encryption flags set to true
    Universe universe = createUniverse("Test K8s Universe", customer.getId(), CloudType.kubernetes);
    Map<String, String> universeConfig = new HashMap<>();
    universeConfig.put(Universe.HELM2_LEGACY, "helm");
    universe.setConfig(universeConfig);
    universe.save();

    Universe.saveDetails(
        universe.getUniverseUUID(),
        universeObject -> {
          UniverseDefinitionTaskParams universeDetails = universeObject.getUniverseDetails();
          PlacementInfo placementInfo = universeDetails.getPrimaryCluster().placementInfo;
          UserIntent userIntent = universeDetails.getPrimaryCluster().userIntent;
          userIntent.enableNodeToNodeEncrypt = true;
          userIntent.enableClientToNodeEncrypt = true;
          userIntent.providerType = CloudType.kubernetes;
          universeDetails.rootCA = initialRootCA;
          universeDetails.setClientRootCA(initialRootCA);
          universeDetails.rootAndClientRootCASame = true;
          universeDetails.upsertPrimaryCluster(userIntent, null, placementInfo);
          universeObject.setUniverseDetails(universeDetails);
        });

    // Create new rootCA for rotation using certificateHelper to properly set up certificate files
    UUID newRootCA = certificateHelper.createRootCA(mockConfig, "test-k8s-new", customer.getUuid());

    // Call certs rotate with only rootCA (not clientRootCA)
    String url =
        "/api/customers/"
            + customer.getUuid()
            + "/universes/"
            + universe.getUniverseUUID()
            + "/upgrade/certs";
    ObjectNode bodyJson = Json.newObject().put("rootCA", newRootCA.toString());
    Result result = doRequestWithAuthTokenAndBody("POST", url, authToken, bodyJson);

    assertOk(result);
    JsonNode json = Json.parse(contentAsString(result));
    assertValue(json, "taskUUID", fakeTaskUUID.toString());

    ArgumentCaptor<CertsRotateParams> argCaptor = ArgumentCaptor.forClass(CertsRotateParams.class);
    verify(mockCommissioner, times(1))
        .submit(eq(TaskType.CertsRotateKubernetesUpgrade), argCaptor.capture());

    CertsRotateParams taskParams = argCaptor.getValue();
    assertEquals(newRootCA, taskParams.rootCA);
    // For K8s universes, clientRootCA should be automatically set to rootCA
    assertEquals(newRootCA, taskParams.getClientRootCA());
    assertEquals(UpgradeOption.ROLLING_UPGRADE, taskParams.upgradeOption);
    assertTrue(taskParams.rootAndClientRootCASame);

    CustomerTask task = CustomerTask.find.query().where().eq("task_uuid", fakeTaskUUID).findOne();
    assertNotNull(task);
    assertThat(task.getCustomerUUID(), allOf(notNullValue(), equalTo(customer.getUuid())));
    assertThat(task.getTargetName(), allOf(notNullValue(), equalTo("Test K8s Universe")));
    assertThat(task.getType(), allOf(notNullValue(), equalTo(CustomerTask.TaskType.CertsRotate)));
    assertAuditEntry(1, customer.getUuid());
  }

  // Tls toggle

  @Test
  public void testTlsToggleWithEmptyParams() {
    UUID fakeTaskUUID = UUID.randomUUID();
    when(mockCommissioner.submit(any(), any())).thenReturn(fakeTaskUUID);
    UUID universeUUID = prepareUniverseForTlsToggle(false, false, null);

    String url =
        "/api/customers/" + customer.getUuid() + "/universes/" + universeUUID + "/upgrade/tls";
    Result result =
        assertPlatformException(
            () -> doRequestWithAuthTokenAndBody("POST", url, authToken, Json.newObject()));
    assertBadRequest(result, "Missing required creator property");

    ArgumentCaptor<TlsToggleParams> argCaptor = ArgumentCaptor.forClass(TlsToggleParams.class);
    verify(mockCommissioner, times(0)).submit(eq(TaskType.TlsToggle), argCaptor.capture());

    assertNull(CustomerTask.find.query().where().eq("task_uuid", fakeTaskUUID).findOne());
    assertAuditEntry(0, customer.getUuid());
  }

  @Test
  public void testTlsToggleWithInvalidUpgradeOption() {
    UUID fakeTaskUUID = UUID.randomUUID();
    when(mockCommissioner.submit(any(), any())).thenReturn(fakeTaskUUID);
    UUID universeUUID = prepareUniverseForTlsToggle(false, false, null);

    String url =
        "/api/customers/" + customer.getUuid() + "/universes/" + universeUUID + "/upgrade/tls";
    ObjectNode bodyJson = prepareRequestBodyForTlsToggle(true, true, null);
    bodyJson.put("upgradeOption", "ROLLING");
    Result result =
        assertPlatformException(
            () -> doRequestWithAuthTokenAndBody("POST", url, authToken, bodyJson));
    assertBadRequest(result, "JsonProcessingException parsing request body");

    ArgumentCaptor<TlsToggleParams> argCaptor = ArgumentCaptor.forClass(TlsToggleParams.class);
    verify(mockCommissioner, times(0)).submit(eq(TaskType.TlsToggle), argCaptor.capture());

    assertNull(CustomerTask.find.query().where().eq("task_uuid", fakeTaskUUID).findOne());
    assertAuditEntry(0, customer.getUuid());
  }

  @Test
  public void testTlsToggleWithNoChangeInParams() {
    UUID fakeTaskUUID = UUID.randomUUID();
    when(mockCommissioner.submit(any(), any())).thenReturn(fakeTaskUUID);
    UUID universeUUID = prepareUniverseForTlsToggle(false, false, null);

    String url =
        "/api/customers/" + customer.getUuid() + "/universes/" + universeUUID + "/upgrade/tls";
    ObjectNode bodyJson = prepareRequestBodyForTlsToggle(false, false, null);
    bodyJson.put("upgradeOption", "Non-Rolling");
    Result result =
        assertPlatformException(
            () -> doRequestWithAuthTokenAndBody("POST", url, authToken, bodyJson));
    assertBadRequest(result, "No changes in Tls parameters");

    ArgumentCaptor<TlsToggleParams> argCaptor = ArgumentCaptor.forClass(TlsToggleParams.class);
    verify(mockCommissioner, times(0)).submit(eq(TaskType.TlsToggle), argCaptor.capture());

    assertNull(CustomerTask.find.query().where().eq("task_uuid", fakeTaskUUID).findOne());
    assertAuditEntry(0, customer.getUuid());
  }

  @Test
  public void testTlsToggleWithInvalidRootCa() {
    UUID fakeTaskUUID = UUID.randomUUID();
    when(mockCommissioner.submit(any(), any())).thenReturn(fakeTaskUUID);
    UUID universeUUID = prepareUniverseForTlsToggle(false, false, null);

    String url =
        "/api/customers/" + customer.getUuid() + "/universes/" + universeUUID + "/upgrade/tls";
    ObjectNode bodyJson = prepareRequestBodyForTlsToggle(true, false, UUID.randomUUID());
    bodyJson.put("upgradeOption", "Non-Rolling");
    Result result =
        assertPlatformException(
            () -> doRequestWithAuthTokenAndBody("POST", url, authToken, bodyJson));
    assertBadRequest(result, "No valid root certificate");

    ArgumentCaptor<TlsToggleParams> argCaptor = ArgumentCaptor.forClass(TlsToggleParams.class);
    verify(mockCommissioner, times(0)).submit(eq(TaskType.TlsToggle), argCaptor.capture());

    assertNull(CustomerTask.find.query().where().eq("task_uuid", fakeTaskUUID).findOne());
    assertAuditEntry(0, customer.getUuid());
  }

  @Test
  public void testTlsToggleWithRootCaUpdate() {
    UUID fakeTaskUUID = UUID.randomUUID();
    when(mockCommissioner.submit(any(), any())).thenReturn(fakeTaskUUID);
    when(mockConfig.getString("yb.storage.path")).thenReturn(TMP_CERTS_PATH);
    UUID certUUID1 = certificateHelper.createRootCA(mockConfig, "test cert 1", customer.getUuid());
    UUID certUUID2 = certificateHelper.createRootCA(mockConfig, "test cert 2", customer.getUuid());
    UUID universeUUID = prepareUniverseForTlsToggle(true, true, certUUID1);

    String url =
        "/api/customers/" + customer.getUuid() + "/universes/" + universeUUID + "/upgrade/tls";
    ObjectNode bodyJson = prepareRequestBodyForTlsToggle(false, true, certUUID2);
    bodyJson.put("upgradeOption", "Non-Rolling");
    Result result =
        assertPlatformException(
            () -> doRequestWithAuthTokenAndBody("POST", url, authToken, bodyJson));
    assertBadRequest(result, "Cannot update root certificate");

    ArgumentCaptor<TlsToggleParams> argCaptor = ArgumentCaptor.forClass(TlsToggleParams.class);
    verify(mockCommissioner, times(0)).submit(eq(TaskType.TlsToggle), argCaptor.capture());

    assertNull(CustomerTask.find.query().where().eq("task_uuid", fakeTaskUUID).findOne());
    assertAuditEntry(0, customer.getUuid());
  }

  @Test
  public void testTlsToggleWithNodesInTransit() {
    UUID fakeTaskUUID = UUID.randomUUID();
    when(mockCommissioner.submit(any(), any())).thenReturn(fakeTaskUUID);
    UUID universeUUID = prepareUniverseForTlsToggle(false, false, null);
    setInTransitNode(universeUUID);

    String url =
        "/api/customers/" + customer.getUuid() + "/universes/" + universeUUID + "/upgrade/tls";
    ObjectNode bodyJson = prepareRequestBodyForTlsToggle(true, true, null);
    // Rolling is not supported due to a bug PLAT-9434.
    bodyJson.put("upgradeOption", "Non-Rolling");
    Result result =
        assertPlatformException(
            () -> doRequestWithAuthTokenAndBody("POST", url, authToken, bodyJson));
    assertBadRequest(result, "as it has nodes in one of");

    ArgumentCaptor<TlsToggleParams> argCaptor = ArgumentCaptor.forClass(TlsToggleParams.class);
    verify(mockCommissioner, times(0)).submit(eq(TaskType.TlsToggle), argCaptor.capture());

    assertNull(CustomerTask.find.query().where().eq("task_uuid", fakeTaskUUID).findOne());
    assertAuditEntry(0, customer.getUuid());
  }

  @Test
  public void testTlsToggleWithValidParams() {
    UUID fakeTaskUUID = FakeDBApplication.buildTaskInfo(null, TaskType.TlsToggle);
    when(mockCommissioner.submit(any(), any())).thenReturn(fakeTaskUUID);
    UUID universeUUID = prepareUniverseForTlsToggle(false, false, null);

    String url =
        "/api/customers/" + customer.getUuid() + "/universes/" + universeUUID + "/upgrade/tls";
    ObjectNode bodyJson = prepareRequestBodyForTlsToggle(true, true, null);
    bodyJson.put("upgradeOption", "Non-Rolling");
    Result result = doRequestWithAuthTokenAndBody("POST", url, authToken, bodyJson);

    assertOk(result);
    JsonNode json = Json.parse(contentAsString(result));
    assertValue(json, "taskUUID", fakeTaskUUID.toString());

    ArgumentCaptor<TlsToggleParams> argCaptor = ArgumentCaptor.forClass(TlsToggleParams.class);
    verify(mockCommissioner, times(1)).submit(eq(TaskType.TlsToggle), argCaptor.capture());

    TlsToggleParams taskParams = argCaptor.getValue();
    assertEquals(UpgradeOption.NON_ROLLING_UPGRADE, taskParams.upgradeOption);
    assertTrue(taskParams.enableNodeToNodeEncrypt);
    assertTrue(taskParams.enableClientToNodeEncrypt);
    assertNotNull(taskParams.rootCA);

    assertNotNull(CustomerTask.find.query().where().eq("task_uuid", fakeTaskUUID).findOne());
    assertAuditEntry(1, customer.getUuid());
  }

  @Test
  public void testTlsToggleRollingUpgrade() {
    UUID fakeTaskUUID = UUID.randomUUID();
    when(mockCommissioner.submit(any(), any())).thenReturn(fakeTaskUUID);
    UUID universeUUID = prepareUniverseForTlsToggle(false, false, null);

    String url =
        "/api/customers/" + customer.getUuid() + "/universes/" + universeUUID + "/upgrade/tls";
    ObjectNode bodyJson = prepareRequestBodyForTlsToggle(true, true, null);
    bodyJson.put("upgradeOption", "Rolling");
    Result result =
        assertPlatformException(
            () -> doRequestWithAuthTokenAndBody("POST", url, authToken, bodyJson));
    assertBadRequest(result, "TLS toggle can only be performed in a non-rolling manner.");

    ArgumentCaptor<TlsToggleParams> argCaptor = ArgumentCaptor.forClass(TlsToggleParams.class);
    verify(mockCommissioner, times(0)).submit(eq(TaskType.TlsToggle), argCaptor.capture());

    assertNull(CustomerTask.find.query().where().eq("task_uuid", fakeTaskUUID).findOne());
    assertAuditEntry(0, customer.getUuid());
  }

  // VMImage Upgrade

  @Test
  public void testVMImageUpgradeWithUnsupportedProvider() {
    UUID fakeTaskUUID = UUID.randomUUID();
    when(mockCommissioner.submit(any(), any())).thenReturn(fakeTaskUUID);
    Provider provider = ModelFactory.onpremProvider(customer);
    UUID universeUUID = prepareUniverseForVMImageUpgrade(provider, "type.small").getUniverseUUID();

    String url =
        "/api/customers/" + customer.getUuid() + "/universes/" + universeUUID + "/upgrade/vm";
    ObjectNode bodyJson = Json.newObject();
    ObjectNode images = Json.newObject();
    UUID uuid = UUID.randomUUID();
    images.put(uuid.toString(), "image-" + uuid);
    bodyJson.set("machineImages", images);
    Result result =
        assertPlatformException(
            () -> doRequestWithAuthTokenAndBody("POST", url, authToken, bodyJson));
    assertBadRequest(result, "VM image upgrade is only supported for cloud providers");

    ArgumentCaptor<VMImageUpgradeParams> argCaptor =
        ArgumentCaptor.forClass(VMImageUpgradeParams.class);
    verify(mockCommissioner, times(0)).submit(eq(TaskType.VMImageUpgrade), argCaptor.capture());

    assertNull(CustomerTask.find.query().where().eq("task_uuid", fakeTaskUUID).findOne());
    assertAuditEntry(0, customer.getUuid());
  }

  @Test
  public void testVMImageUpgradeWithEphemeralStorage() {
    UUID fakeTaskUUID = UUID.randomUUID();
    when(mockCommissioner.submit(any(), any())).thenReturn(fakeTaskUUID);
    Provider provider = ModelFactory.awsProvider(customer);
    UUID universeUUID = prepareUniverseForVMImageUpgrade(provider, "i3.xlarge").getUniverseUUID();

    String url =
        "/api/customers/" + customer.getUuid() + "/universes/" + universeUUID + "/upgrade/vm";
    ObjectNode bodyJson = Json.newObject();
    ObjectNode images = Json.newObject();
    UUID uuid = UUID.randomUUID();
    images.put(uuid.toString(), "image-" + uuid);
    bodyJson.set("machineImages", images);
    Result result =
        assertPlatformException(
            () -> doRequestWithAuthTokenAndBody("POST", url, authToken, bodyJson));
    assertBadRequest(result, "Cannot upgrade a universe with ephemeral storage");

    ArgumentCaptor<VMImageUpgradeParams> argCaptor =
        ArgumentCaptor.forClass(VMImageUpgradeParams.class);
    verify(mockCommissioner, times(0)).submit(eq(TaskType.VMImageUpgrade), argCaptor.capture());

    assertNull(CustomerTask.find.query().where().eq("task_uuid", fakeTaskUUID).findOne());
    assertAuditEntry(0, customer.getUuid());
  }

  @Test
  public void testVMImageUpgradeWithNoImage() {
    UUID fakeTaskUUID = UUID.randomUUID();
    when(mockCommissioner.submit(any(), any())).thenReturn(fakeTaskUUID);
    Provider provider = ModelFactory.awsProvider(customer);
    UUID universeUUID = prepareUniverseForVMImageUpgrade(provider, "c5.xlarge").getUniverseUUID();

    String url =
        "/api/customers/" + customer.getUuid() + "/universes/" + universeUUID + "/upgrade/vm";
    Result result =
        assertPlatformException(
            () -> doRequestWithAuthTokenAndBody("POST", url, authToken, Json.newObject()));
    assertBadRequest(result, "machineImages/imageBundle param is required.");

    ArgumentCaptor<VMImageUpgradeParams> argCaptor =
        ArgumentCaptor.forClass(VMImageUpgradeParams.class);
    verify(mockCommissioner, times(0)).submit(eq(TaskType.VMImageUpgrade), argCaptor.capture());

    assertNull(CustomerTask.find.query().where().eq("task_uuid", fakeTaskUUID).findOne());
    assertAuditEntry(0, customer.getUuid());
  }

  @Test
  public void testVMImageUpgradeValidParams() {
    UUID fakeTaskUUID = FakeDBApplication.buildTaskInfo(null, TaskType.VMImageUpgrade);
    when(mockCommissioner.submit(any(), any())).thenReturn(fakeTaskUUID);
    Provider provider = ModelFactory.awsProvider(customer);
    Universe universe = prepareUniverseForVMImageUpgrade(provider, "c5.xlarge");
    UUID regionUuid =
        universe.getUniverseDetails().getPrimaryCluster().userIntent.regionList.get(0);

    String url =
        "/api/customers/"
            + customer.getUuid()
            + "/universes/"
            + universe.getUniverseUUID()
            + "/upgrade/vm";
    ObjectNode bodyJson = Json.newObject();
    ObjectNode images = Json.newObject();
    images.put(regionUuid.toString(), "image-" + regionUuid);
    bodyJson.set("machineImages", images);
    Result result = doRequestWithAuthTokenAndBody("POST", url, authToken, bodyJson);

    assertOk(result);
    JsonNode json = Json.parse(contentAsString(result));
    assertValue(json, "taskUUID", fakeTaskUUID.toString());

    ArgumentCaptor<VMImageUpgradeParams> argCaptor =
        ArgumentCaptor.forClass(VMImageUpgradeParams.class);
    verify(mockCommissioner, times(1)).submit(eq(TaskType.VMImageUpgrade), argCaptor.capture());

    VMImageUpgradeParams taskParams = argCaptor.getValue();
    assertEquals(UpgradeOption.ROLLING_UPGRADE, taskParams.upgradeOption);
    assertEquals("image-" + regionUuid, taskParams.machineImages.get(regionUuid));

    CustomerTask task = CustomerTask.find.query().where().eq("task_uuid", fakeTaskUUID).findOne();
    assertNotNull(task);
    assertThat(task.getCustomerUUID(), allOf(notNullValue(), equalTo(customer.getUuid())));
    assertThat(task.getTargetName(), allOf(notNullValue(), equalTo("Test Universe")));
    assertThat(
        task.getType(), allOf(notNullValue(), equalTo(CustomerTask.TaskType.VMImageUpgrade)));
    assertAuditEntry(1, customer.getUuid());
  }

  // Thirdparty upgrade

  @Test
  public void testThirdpartyUpgradeNonRolling() {
    PlatformServiceException exception =
        assertThrows(
            PlatformServiceException.class,
            () ->
                runUpgrade(
                    defaultUniverse,
                    p -> {
                      p.upgradeOption = UpgradeOption.NON_ROLLING_UPGRADE;
                    },
                    ThirdpartySoftwareUpgradeParams.class,
                    "thirdparty_software"));
    assertTrue(
        exception
            .getUserVisibleMessage()
            .contains("Only ROLLING_UPGRADE option is supported for upgrade thirdparty software."));
    verifyNoActions();
  }

  @Test
  public void testThirdpartyUpgradeOnpremWithManual() {
    Universe onprem = ModelFactory.createUniverse("onprem", customer.getId(), CloudType.onprem);
    Provider provider = Util.getSingleProvider(onprem.getUniverseDetails().getPrimaryCluster());
    provider.getDetails().skipProvisioning = true;
    provider.save();
    assertTrue(Util.isOnPremManualProvisioning(onprem));
    PlatformServiceException exception =
        assertThrows(
            PlatformServiceException.class,
            () ->
                runUpgrade(
                    onprem, p -> {}, ThirdpartySoftwareUpgradeParams.class, "thirdparty_software"));
    assertTrue(
        exception
            .getUserVisibleMessage()
            .contains(
                "Cannot run thirdparty software upgrade for onprem with manual provisioning"));
    verifyNoActions();
  }

  // Resize node

  @Test
  public void testResizeNodeNoChages() {
    PlatformServiceException exception =
        assertThrows(
            PlatformServiceException.class,
            () -> runUpgrade(defaultUniverse, p -> {}, ResizeNodeParams.class, "resize_node"));
    assertTrue(exception.getMessage().contains("No changes!"));
    verifyNoActions();
  }

  @Test
  public void testResizeNodeDecreaseVolumeSize() {
    defaultUniverse =
        Universe.saveDetails(
            defaultUniverse.getUniverseUUID(),
            universe -> {
              TestUtils.existingProviderInitializer(
                      universe.getUniverseDetails().getPrimaryCluster().userIntent)
                  .setDeviceInfo(ApiUtils.getDummyDeviceInfo(1, 100));
            });
    PlatformServiceException exception =
        assertThrows(
            PlatformServiceException.class,
            () ->
                runUpgrade(
                    defaultUniverse,
                    p -> {
                      TestUtils.updateDeviceInfo(
                          p.getPrimaryCluster().userIntent,
                          UniverseTaskBase.ServerType.TSERVER,
                          deviceInfo -> deviceInfo.volumeSize--);
                    },
                    ResizeNodeParams.class,
                    "resize_node"));
    assertTrue(exception.getMessage().contains("Disk size cannot be decreased. It was"));
    verifyNoActions();
  }

  // Systemd upgrade

  @Test
  public void testSystemdUpgradeNonRolling() {
    PlatformServiceException exception =
        assertThrows(
            PlatformServiceException.class,
            () ->
                runUpgrade(
                    defaultUniverse,
                    p -> {
                      p.upgradeOption = UpgradeOption.NON_ROLLING_UPGRADE;
                    },
                    SystemdUpgradeParams.class,
                    "systemd"));
    assertTrue(
        exception
            .getUserVisibleMessage()
            .contains("Only ROLLING_UPGRADE option is supported for systemd upgrades."));
    verifyNoActions();
  }

  // Reboot
  @Test
  public void testRebootUniverse() {
    UUID fakeTaskUUID = FakeDBApplication.buildTaskInfo(null, TaskType.RebootUniverse);
    when(mockCommissioner.submit(any(), any())).thenReturn(fakeTaskUUID);
    UUID universeUUID = createUniverse(customer.getId()).getUniverseUUID();

    String url =
        "/api/customers/" + customer.getUuid() + "/universes/" + universeUUID + "/upgrade/reboot";
    ObjectNode bodyJson = Json.newObject().put("upgradeOption", "Rolling");
    Result result = doRequestWithAuthTokenAndBody("POST", url, authToken, bodyJson);

    assertOk(result);
    JsonNode json = Json.parse(contentAsString(result));
    assertValue(json, "taskUUID", fakeTaskUUID.toString());

    ArgumentCaptor<UpgradeTaskParams> argCaptor = ArgumentCaptor.forClass(UpgradeTaskParams.class);
    verify(mockCommissioner, times(1)).submit(eq(TaskType.RebootUniverse), argCaptor.capture());

    UpgradeTaskParams taskParams = argCaptor.getValue();
    assertEquals(UpgradeOption.ROLLING_UPGRADE, taskParams.upgradeOption);

    CustomerTask task = CustomerTask.find.query().where().eq("task_uuid", fakeTaskUUID).findOne();
    assertNotNull(task);
    assertThat(task.getCustomerUUID(), allOf(notNullValue(), equalTo(customer.getUuid())));
    assertThat(task.getTargetName(), allOf(notNullValue(), equalTo("Test Universe")));
    assertThat(
        task.getType(), allOf(notNullValue(), equalTo(CustomerTask.TaskType.RebootUniverse)));
    assertAuditEntry(1, customer.getUuid());
  }

  private UUID prepareUniverseForCertsRotate(boolean onprem)
      throws IOException, NoSuchAlgorithmException {
    UUID rootCA = UUID.randomUUID();
    UUID clientRootCA = UUID.randomUUID();
    createTempFile("upgrade_universe_controller_test_ca.crt", cert1Contents);
    if (onprem) {
      Date date = new Date();

      CertificateParams.CustomCertInfo customCertInfo = new CertificateParams.CustomCertInfo();
      customCertInfo.rootCertPath = "rootCertPath";
      customCertInfo.nodeCertPath = "nodeCertPath";
      customCertInfo.nodeKeyPath = "nodeKeyPath";
      CertificateInfo.create(
          rootCA,
          customer.getUuid(),
          "test1",
          date,
          date,
          TestHelper.TMP_PATH + "/upgrade_universe_controller_test_ca.crt",
          customCertInfo);
    } else {
      createTempFile("upgrade_universe_controller_test_ca2.crt", cert2Contents);
      CertificateInfo.create(
          rootCA,
          customer.getUuid(),
          "test1",
          new Date(),
          new Date(),
          "privateKey",
          TestHelper.TMP_PATH + "/upgrade_universe_controller_test_ca.crt",
          CertConfigType.SelfSigned);
      CertificateInfo.create(
          clientRootCA,
          customer.getUuid(),
          "test2",
          new Date(),
          new Date(),
          "privateKey",
          TestHelper.TMP_PATH + "/upgrade_universe_controller_test_ca2.crt",
          CertConfigType.SelfSigned);
    }

    UUID universeUUID = createUniverse(customer.getId()).getUniverseUUID();
    Universe.saveDetails(universeUUID, ApiUtils.mockUniverseUpdater());
    return Universe.saveDetails(
            universeUUID,
            universe -> {
              UniverseDefinitionTaskParams universeDetails = universe.getUniverseDetails();
              PlacementInfo placementInfo = universeDetails.getPrimaryCluster().placementInfo;
              UserIntent userIntent = universeDetails.getPrimaryCluster().userIntent;
              userIntent.enableNodeToNodeEncrypt = true;
              userIntent.enableClientToNodeEncrypt = true;
              if (onprem) {
                universeDetails.rootCA = rootCA;
                universeDetails.rootAndClientRootCASame = true;
                userIntent.providerType = CloudType.onprem;
              } else {
                universeDetails.rootCA = rootCA;
                universeDetails.setClientRootCA(clientRootCA);
                universeDetails.rootAndClientRootCASame = false;
                userIntent.providerType = CloudType.aws;
              }
              universeDetails.upsertPrimaryCluster(userIntent, null, placementInfo);
              // Modifying default values to make sure these params are merged into taskParams.
              universeDetails.setTxnTableWaitCountFlag = !universeDetails.setTxnTableWaitCountFlag;
              universeDetails.allowInsecure = !universeDetails.allowInsecure;
              universe.setUniverseDetails(universeDetails);
            })
        .getUniverseUUID();
  }

  private ObjectNode prepareRequestBodyForCertsRotate(boolean onprem)
      throws IOException, NoSuchAlgorithmException {
    UUID rootCA = UUID.randomUUID();
    UUID clientRootCA = UUID.randomUUID();
    createTempFile("upgrade_universe_controller_test_ca2.crt", cert2Contents);
    if (onprem) {
      Date date = new Date();

      CertificateParams.CustomCertInfo customCertInfo = new CertificateParams.CustomCertInfo();
      customCertInfo.rootCertPath = "rootCertPath1";
      customCertInfo.nodeCertPath = "nodeCertPath1";
      customCertInfo.nodeKeyPath = "nodeKeyPath1";
      CertificateInfo.create(
          rootCA,
          customer.getUuid(),
          "test2",
          date,
          date,
          TestHelper.TMP_PATH + "/upgrade_universe_controller_test_ca2.crt",
          customCertInfo);
      return Json.newObject()
          .put("rootCA", rootCA.toString())
          .put("clientRootCA", rootCA.toString());
    } else {
      createTempFile("upgrade_universe_controller_test_ca.crt", cert1Contents);
      CertificateInfo.create(
          rootCA,
          customer.getUuid(),
          "test3",
          new Date(),
          new Date(),
          "privateKey",
          TestHelper.TMP_PATH + "/upgrade_universe_controller_test_ca2.crt",
          CertConfigType.SelfSigned);
      CertificateInfo.create(
          clientRootCA,
          customer.getUuid(),
          "test4",
          new Date(),
          new Date(),
          "privateKey",
          TestHelper.TMP_PATH + "/upgrade_universe_controller_test_ca.crt",
          CertConfigType.SelfSigned);
      return Json.newObject()
          .put("rootCA", rootCA.toString())
          .put("clientRootCA", clientRootCA.toString());
    }
  }

  private UUID prepareUniverseForTlsToggle(
      boolean enableNodeToNodeEncrypt, boolean enableClientToNodeEncrypt, UUID rootCA) {
    UUID universeUUID = createUniverse(customer.getId()).getUniverseUUID();
    Universe.saveDetails(universeUUID, ApiUtils.mockUniverseUpdater());
    // Update current TLS params
    Universe.saveDetails(
        universeUUID,
        universe -> {
          UniverseDefinitionTaskParams universeDetails = universe.getUniverseDetails();
          PlacementInfo placementInfo = universeDetails.getPrimaryCluster().placementInfo;
          UserIntent userIntent = universeDetails.getPrimaryCluster().userIntent;
          userIntent.providerType = CloudType.aws;
          userIntent.enableNodeToNodeEncrypt = enableNodeToNodeEncrypt;
          userIntent.enableClientToNodeEncrypt = enableClientToNodeEncrypt;
          universeDetails.rootAndClientRootCASame = true;
          universeDetails.rootCA = rootCA;
          universeDetails.setClientRootCA(rootCA);
          universeDetails.upsertPrimaryCluster(
              userIntent, universeDetails.getPrimaryCluster().getPartitions(), placementInfo);
          universe.setUniverseDetails(universeDetails);
        });
    return universeUUID;
  }

  private ObjectNode prepareRequestBodyForTlsToggle(
      boolean enableNodeToNodeEncrypt, boolean enableClientToNodeEncrypt, UUID rootCA) {
    return Json.newObject()
        .put("enableNodeToNodeEncrypt", enableNodeToNodeEncrypt)
        .put("enableClientToNodeEncrypt", enableClientToNodeEncrypt)
        .put("rootCA", rootCA != null ? rootCA.toString() : "");
  }

  // KubernetesOverridesUpgradeParams.verifyParams walks placement + kubeconfig via
  // KubernetesUtil.validateUpgradeServiceEndpoints. A bare ModelFactory k8s universe has
  // null/empty placement and no KUBECONFIG, which NPEs or throws "No config found".
  private Universe prepareK8sUniverseForOverridesUpgrade(String universeName) {
    Universe universe = createUniverse(universeName, customer.getId(), CloudType.kubernetes);
    Provider provider =
        Provider.getOrBadRequest(
            UUID.fromString(universe.getUniverseDetails().getPrimaryCluster().userIntent.provider));
    provider.setConfigMap(ImmutableMap.of("KUBECONFIG", "test"));
    provider.save();
    Region region = Region.create(provider, "region-1", "PlacementRegion 1", "default-image");
    AvailabilityZone az =
        AvailabilityZone.createOrThrow(region, "az-1", "PlacementAZ 1", "subnet-1");
    universe =
        Universe.saveDetails(
            universe.getUniverseUUID(),
            u -> {
              PlacementInfo placementInfo = new PlacementInfo();
              PlacementInfoUtil.addPlacementZone(az.getUuid(), placementInfo, 1, 1, false);
              UniverseDefinitionTaskParams details = u.getUniverseDetails();
              UserIntent userIntent = details.getPrimaryCluster().userIntent;
              userIntent.regionList = ImmutableList.of(region.getUuid());
              details.upsertPrimaryCluster(userIntent, null, placementInfo);
              u.setUniverseDetails(details);
            });
    Map<String, String> universeConfig = new HashMap<>();
    universeConfig.put(Universe.HELM2_LEGACY, "helm");
    universe.setConfig(universeConfig);
    universe.save();
    return universe;
  }

  private Universe prepareUniverseForVMImageUpgrade(Provider provider, String instanceTypeString) {
    when(mockConfig.getBoolean("yb.cloud.enabled")).thenReturn(true);

    Region region = Region.create(provider, "region", "Region", "yb-image-1");
    AvailabilityZone availabilityZone =
        AvailabilityZone.createOrThrow(region, "az", "AZ", "subnet");
    UUID universeUUID = createUniverse(customer.getId()).getUniverseUUID();
    Universe.saveDetails(universeUUID, ApiUtils.mockUniverseUpdater());

    return Universe.saveDetails(
        universeUUID,
        universe -> {
          UniverseDefinitionTaskParams universeDetails = universe.getUniverseDetails();
          PlacementInfo placementInfo = new PlacementInfo();
          PlacementInfoUtil.addPlacementZone(
              availabilityZone.getUuid(), placementInfo, 1, 2, false);
          universeDetails.getPrimaryCluster().placementInfo = placementInfo;

          InstanceType instanceType =
              InstanceType.upsert(
                  provider.getUuid(),
                  instanceTypeString,
                  10,
                  5.5,
                  new InstanceType.InstanceTypeDetails());

          UserIntent userIntent = universeDetails.getPrimaryCluster().userIntent;
          userIntent.numNodes = 3;
          userIntent.replicationFactor = 3;
          userIntent.regionList = ImmutableList.of(region.getUuid());

          TestUtils.initUserIntent(
              userIntent,
              provider,
              instanceType.getInstanceTypeCode(),
              ApiUtils.getDummyDeviceInfo(1, 100),
              "demo-access");

          universeDetails.upsertPrimaryCluster(userIntent, null, placementInfo);

          universeDetails.nodeDetailsSet = new HashSet<>();
          for (int idx = 0; idx <= userIntent.numNodes; idx++) {
            NodeDetails node = new NodeDetails();
            node.nodeIdx = idx;
            node.placementUuid = universeDetails.getPrimaryCluster().uuid;
            node.nodeName = "host-n" + idx;
            node.isMaster = true;
            node.isTserver = true;
            node.cloudInfo = new CloudSpecificInfo();
            node.cloudInfo.private_ip = "1.2.3." + idx;
            node.cloudInfo.az = availabilityZone.getCode();
            node.cloudInfo.instance_type = instanceTypeString;
            node.azUuid = availabilityZone.getUuid();
            universeDetails.nodeDetailsSet.add(node);
          }

          for (NodeDetails node : universeDetails.nodeDetailsSet) {
            node.nodeUuid = UUID.randomUUID();
          }

          universe.setUniverseDetails(universeDetails);
        });
  }

  // Change the node state to removed, for one of the nodes in the given universe uuid.
  private void setInTransitNode(UUID universeUUID) {
    Universe.UniverseUpdater updater =
        universe -> {
          UniverseDefinitionTaskParams universeDetails = universe.getUniverseDetails();
          NodeDetails node = universeDetails.nodeDetailsSet.iterator().next();
          node.state = NodeState.Removed;
          universe.setUniverseDetails(universeDetails);
        };
    Universe.saveDetails(universeUUID, updater);
  }

  /**
   * This class mocks the runtime config, where the block for operator-owned resources reads false.
   * Turn the block on, as it is by default.
   */
  private void enableOperatorBlock() {
    when(mockConfig.getBoolean(GlobalConfKeys.blockOperatorApiResources.getKey())).thenReturn(true);
  }

  @Test
  public void testRollbackUpgradeBlockedForOperatorOwnedUniverse() {
    enableOperatorBlock();
    Universe.saveDetails(
        defaultUniverse.getUniverseUUID(),
        u -> u.getUniverseDetails().isKubernetesOperatorControlled = true);
    defaultUniverse = Universe.getOrBadRequest(defaultUniverse.getUniverseUUID());

    Result result = runUpgrade(defaultUniverse, p -> {}, RollbackUpgradeParams.class, "rollback");

    assertEquals(FORBIDDEN, result.status());
    assertThat(contentAsString(result), containsString("controlled by kubernetes operator"));
    verifyNoActions();
  }

  @Test
  public void testRollbackUpgradeNotBlockedForUniverseNotOwnedByOperator() {
    enableOperatorBlock();
    PlatformServiceException exception =
        assertThrows(
            PlatformServiceException.class,
            () -> runUpgrade(defaultUniverse, p -> {}, RollbackUpgradeParams.class, "rollback"));

    // Past the operator check: the handler rejects it, since no upgrade is there to roll back.
    assertNotEquals(FORBIDDEN, exception.getHttpStatus());
  }
}
