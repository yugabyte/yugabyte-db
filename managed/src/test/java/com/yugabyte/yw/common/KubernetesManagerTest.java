// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.common;

import static com.yugabyte.yw.common.ApiUtils.getTestUserIntent;
import static com.yugabyte.yw.common.ModelFactory.createUniverse;
import static org.junit.Assert.assertEquals;
import static org.junit.Assert.assertFalse;
import static org.junit.Assert.assertThrows;
import static org.junit.Assert.assertTrue;
import static org.junit.Assert.fail;
import static org.mockito.ArgumentMatchers.any;
import static org.mockito.ArgumentMatchers.anyBoolean;
import static org.mockito.ArgumentMatchers.anyList;
import static org.mockito.ArgumentMatchers.anyMap;
import static org.mockito.ArgumentMatchers.anyString;
import static org.mockito.Mockito.times;
import static org.mockito.Mockito.when;

import com.fasterxml.jackson.databind.JsonNode;
import com.fasterxml.jackson.databind.ObjectMapper;
import com.fasterxml.jackson.databind.node.ArrayNode;
import com.google.common.collect.ImmutableList;
import com.google.common.collect.ImmutableMap;
import com.typesafe.config.Config;
import com.yugabyte.yw.commissioner.Common;
import com.yugabyte.yw.commissioner.tasks.UniverseTaskBase.ServerType;
import com.yugabyte.yw.commissioner.tasks.subtasks.KubernetesCommandExecutor;
import com.yugabyte.yw.common.config.RuntimeConfGetter;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams.Cluster;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams.ClusterType;
import com.yugabyte.yw.models.AvailabilityZone;
import com.yugabyte.yw.models.Customer;
import com.yugabyte.yw.models.InstanceType;
import com.yugabyte.yw.models.Provider;
import com.yugabyte.yw.models.Region;
import com.yugabyte.yw.models.Universe;
import com.yugabyte.yw.models.helpers.NodeDetails;
import com.yugabyte.yw.models.helpers.PlacementInfo;
import java.io.File;
import java.io.FileInputStream;
import java.io.IOException;
import java.nio.file.Files;
import java.nio.file.Path;
import java.nio.file.Paths;
import java.time.Duration;
import java.util.ArrayList;
import java.util.HashMap;
import java.util.HashSet;
import java.util.List;
import java.util.Map;
import java.util.Optional;
import java.util.Set;
import java.util.concurrent.CancellationException;
import java.util.concurrent.atomic.AtomicBoolean;
import java.util.stream.Collectors;
import junitparams.JUnitParamsRunner;
import junitparams.Parameters;
import org.apache.commons.io.FileUtils;
import org.junit.After;
import org.junit.Before;
import org.junit.Test;
import org.junit.runner.RunWith;
import org.mockito.ArgumentCaptor;
import org.mockito.Captor;
import org.mockito.Mock;
import org.mockito.Mockito;
import org.mockito.Mockito.*;
import org.mockito.MockitoAnnotations;
import org.yaml.snakeyaml.Yaml;

@RunWith(JUnitParamsRunner.class)
public class KubernetesManagerTest extends FakeDBApplication {

  @Mock ShellProcessHandler shellProcessHandler;
  @Mock FileHelperService fileHelperService;
  @Mock RuntimeConfGetter mockConfGetter;

  ShellKubernetesManager kubernetesManager;

  @Mock Config mockAppConfig;

  Provider defaultProvider;
  Customer defaultCustomer;
  Universe universe;
  Provider kubernetesProvider;
  ReleaseManager releaseManager;

  @Captor ArgumentCaptor<List<String>> command;

  @Captor ArgumentCaptor<ShellProcessContext> context;
  Map<String, String> configProvider = new HashMap<String, String>();

  static String TMP_CHART_PATH = "/tmp/yugaware_tests/KubernetesManagerTest/charts";

  @Before
  public void setUp() {
    MockitoAnnotations.initMocks(this);
    defaultCustomer = ModelFactory.testCustomer();
    defaultProvider = ModelFactory.newProvider(defaultCustomer, Common.CloudType.kubernetes);
    universe = ModelFactory.createUniverse("testUniverse", defaultCustomer.getId());
    configProvider.put("KUBECONFIG", "test");
    defaultProvider.setConfigMap(configProvider);
    defaultProvider.save();
    new File(TMP_CHART_PATH).mkdirs();
    releaseManager = app.injector().instanceOf(ReleaseManager.class);
    kubernetesManager = new ShellKubernetesManager(shellProcessHandler, fileHelperService);
    kubernetesProvider = ModelFactory.kubernetesProvider(defaultCustomer);
  }

  @After
  public void tearDown() throws IOException {
    FileUtils.deleteDirectory(new File(TMP_CHART_PATH));
  }

  private void runCommand(KubernetesCommandExecutor.CommandType commandType) {
    runCommand(commandType, "2.8.0.0-b1");
  }

  private void runCommand(
      KubernetesCommandExecutor.CommandType commandType, String ybSoftwareVersion) {
    ShellResponse response = ShellResponse.create(0, "{}");
    when(shellProcessHandler.run(anyList(), any(ShellProcessContext.class))).thenReturn(response);

    int numOfCalls = 1;
    switch (commandType) {
      case HELM_INSTALL:
        kubernetesManager.helmInstall(
            universe.getUniverseUUID(),
            ybSoftwareVersion,
            configProvider,
            defaultProvider.getUuid(),
            "demo-universe",
            "demo-namespace",
            "/tmp/override.yml");
        break;
      case HELM_UPGRADE:
        kubernetesManager.helmUpgrade(
            universe.getUniverseUUID(),
            ybSoftwareVersion,
            configProvider,
            "demo-universe",
            "demo-namespace",
            "/tmp/override.yml");
        break;
      case POD_INFO:
        kubernetesManager.getPodInfos(configProvider, "demo-universe", "demo-namespace");
        break;
      case HELM_DELETE:
        kubernetesManager.helmDelete(configProvider, "demo-universe", "demo-namespace");
        break;
    }

    Mockito.verify(shellProcessHandler, times(numOfCalls))
        .run(command.capture(), context.capture());
  }

  @Test
  public void getMasterServiceIPs() {
    ShellResponse response = ShellResponse.create(0, "{}");
    when(shellProcessHandler.run(anyList(), any(ShellProcessContext.class))).thenReturn(response);
    Throwable exception =
        assertThrows(
            RuntimeException.class,
            () ->
                kubernetesManager.getPreferredServiceIP(
                    configProvider, "demo-az1", "demo-universe", true, false, universe.getName()));
    Mockito.verify(shellProcessHandler, times(1)).run(command.capture(), context.capture());
    assertEquals(
        ImmutableList.of(
            "kubectl",
            "get",
            "svc",
            "--namespace",
            "demo-universe",
            "-l",
            "release=demo-az1,app=yb-master,service-type notin (headless, non-endpoint)",
            "-o",
            "json"),
        command.getValue());
    assertEquals(
        "There must be atleast one Master or TServer endpoint service, got 0",
        exception.getMessage());
  }

  @Test
  public void getTserverServiceIPs() {
    ShellResponse response = ShellResponse.create(0, "{\"items\": [{\"kind\": \"Service\"}]}");
    when(shellProcessHandler.run(anyList(), any(ShellProcessContext.class))).thenReturn(response);
    kubernetesManager.getPreferredServiceIP(
        configProvider, "demo-az2", "demo-universe", false, true, universe.getName());
    Mockito.verify(shellProcessHandler, times(1)).run(command.capture(), context.capture());
    assertEquals(
        ImmutableList.of(
            "kubectl",
            "get",
            "svc",
            "--namespace",
            "demo-universe",
            "-l",
            "app.kubernetes.io/part-of=testUniverse,app.kubernetes.io/name=yb-tserver,"
                + "service-type notin (headless, non-endpoint)",
            "-o",
            "json"),
        command.getValue());
  }

  @Test
  public void getServices() {
    ShellResponse response = ShellResponse.create(0, "{}");
    when(shellProcessHandler.run(anyList(), any(ShellProcessContext.class))).thenReturn(response);
    kubernetesManager.getServices(configProvider, "demo-universe", "demo-ns");
    Mockito.verify(shellProcessHandler, times(1)).run(command.capture(), context.capture());
    assertEquals(
        ImmutableList.of(
            "kubectl",
            "get",
            "services",
            "--namespace",
            "demo-ns",
            "-o",
            "json",
            "-l",
            "release=" + "demo-universe"),
        command.getValue());
  }

  @Test
  @Parameters({
    "kubernetes/statefulset_list_without_gflags_checksum.json",
    "kubernetes/statefulset_list_with_gflags_checksum.json",
  })
  public void testGetStatefulSetServerTypeGflagsChecksum(String outputFilePath) throws IOException {
    String kubectlResponse = TestUtils.readResource(outputFilePath);
    ShellResponse response = ShellResponse.create(0, kubectlResponse);
    when(shellProcessHandler.run(anyList(), any(ShellProcessContext.class))).thenReturn(response);
    Map<ServerType, String> serverTypeChecksumMap =
        kubernetesManager.getServerTypeGflagsChecksumMap(
            "test-ns", "test-release", configProvider, true /* newNamingStyle */);
    Mockito.verify(shellProcessHandler, times(1)).run(command.capture(), context.capture());
    assertEquals(
        ImmutableList.of(
            "kubectl",
            "get",
            "sts",
            "--namespace",
            "test-ns",
            "-o",
            "json",
            "-l",
            "release=" + "test-release"),
        command.getValue());

    // Verify checksum entries are as expected
    ObjectMapper mapper = new ObjectMapper();
    ArrayNode stsArray = (ArrayNode) mapper.readTree(kubectlResponse).get("items");
    for (JsonNode sts : stsArray) {
      JsonNode annotations = sts.get("spec").get("template").get("metadata").get("annotations");
      String expected =
          annotations.hasNonNull("checksum/gflags")
              ? annotations.get("checksum/gflags").asText()
              : "";
      if (sts.get("metadata")
          .get("labels")
          .get("app.kubernetes.io/name")
          .asText()
          .equals("yb-master")) {
        assertEquals(expected, serverTypeChecksumMap.get(ServerType.MASTER));
      } else {
        assertEquals(expected, serverTypeChecksumMap.get(ServerType.TSERVER));
      }
    }
  }

  @Test
  @Parameters({"kubernetes/statefulset_oldnaming_list_with_gflags_checksum.json"})
  public void testGetStatefulSetServerTypeGflagsChecksumOldNaming(String outputFilePath)
      throws IOException {
    String kubectlResponse = TestUtils.readResource(outputFilePath);
    ShellResponse response = ShellResponse.create(0, kubectlResponse);
    when(shellProcessHandler.run(anyList(), any(ShellProcessContext.class))).thenReturn(response);
    Map<ServerType, String> serverTypeChecksumMap =
        kubernetesManager.getServerTypeGflagsChecksumMap(
            "test-ns", "test-release", configProvider, false /* newNamingStyle */);
    Mockito.verify(shellProcessHandler, times(1)).run(command.capture(), context.capture());
    assertEquals(
        ImmutableList.of(
            "kubectl",
            "get",
            "sts",
            "--namespace",
            "test-ns",
            "-o",
            "json",
            "-l",
            "release=" + "test-release"),
        command.getValue());

    // Verify checksum entries are as expected
    ObjectMapper mapper = new ObjectMapper();
    ArrayNode stsArray = (ArrayNode) mapper.readTree(kubectlResponse).get("items");
    for (JsonNode sts : stsArray) {
      JsonNode annotations = sts.get("spec").get("template").get("metadata").get("annotations");
      String expected =
          annotations.hasNonNull("checksum/gflags")
              ? annotations.get("checksum/gflags").asText()
              : "";
      if (sts.get("metadata").get("labels").get("app").asText().equals("yb-master")) {
        assertEquals(expected, serverTypeChecksumMap.get(ServerType.MASTER));
      } else {
        assertEquals(expected, serverTypeChecksumMap.get(ServerType.TSERVER));
      }
    }
  }

  @Test
  public void testCheckStatefulSetStatus_Failure_ReplicaMismatch() {
    ShellResponse response1 = ShellResponse.create(0, "statefulset1");
    ShellResponse response2 =
        ShellResponse.create(0, "replicas=3|readyReplicas=1|availableReplicas=1");
    Map<String, String> testConfig = new HashMap<String, String>();
    when(shellProcessHandler.run(anyList(), any(ShellProcessContext.class))).thenReturn(response1);
    when(shellProcessHandler.run(anyList(), any(ShellProcessContext.class))).thenReturn(response2);
    boolean status =
        kubernetesManager.checkStatefulSetStatus(testConfig, "test-ns", "test-release", 3);
    assertEquals(false, status);
  }

  @Test
  public void testCheckStatefulSetStatus_success() {
    ShellResponse response1 = ShellResponse.create(0, "statefulset1");
    ShellResponse response2 =
        ShellResponse.create(0, "replicas=3|readyReplicas=3|availableReplicas=3");
    Map<String, String> testConfig = new HashMap<String, String>();
    when(shellProcessHandler.run(anyList(), any(ShellProcessContext.class))).thenReturn(response1);
    when(shellProcessHandler.run(anyList(), any(ShellProcessContext.class))).thenReturn(response2);
    boolean status =
        kubernetesManager.checkStatefulSetStatus(testConfig, "test-ns", "test-release", 3);
    assertEquals(true, status);
  }

  @Test
  public void testCheckStatefulSetStatus_success_malformed_1() {
    ShellResponse response1 = ShellResponse.create(0, "statefulset1");
    ShellResponse response2 =
        ShellResponse.create(0, "replicas=3|readyReplicas=3|availableReplicas=");
    Map<String, String> testConfig = new HashMap<String, String>();
    when(shellProcessHandler.run(anyList(), any(ShellProcessContext.class))).thenReturn(response1);
    when(shellProcessHandler.run(anyList(), any(ShellProcessContext.class))).thenReturn(response2);
    boolean status =
        kubernetesManager.checkStatefulSetStatus(testConfig, "test-ns", "test-release", 3);
    assertEquals(true, status);
  }

  @Test
  public void testCheckStatefulSetStatus_success_malformed_2() {
    ShellResponse response1 = ShellResponse.create(0, "statefulset1");
    ShellResponse response2 =
        ShellResponse.create(0, "replicas=3|readyReplicas=|availableReplicas=3");
    Map<String, String> testConfig = new HashMap<String, String>();
    when(shellProcessHandler.run(anyList(), any(ShellProcessContext.class))).thenReturn(response1);
    when(shellProcessHandler.run(anyList(), any(ShellProcessContext.class))).thenReturn(response2);
    boolean status =
        kubernetesManager.checkStatefulSetStatus(testConfig, "test-ns", "test-release", 3);
    assertEquals(true, status);
  }

  // PLAT-22918: zero replicas is ready only when zero are expected.
  private Object[] statefulSetStatusParams() {
    return new Object[] {
      new Object[] {"replicas=0|readyReplicas=|availableReplicas=", 0, true},
      new Object[] {"replicas=0|readyReplicas=|availableReplicas=3", 3, false},
      new Object[] {"replicas=|readyReplicas=|availableReplicas=", 0, false},
      new Object[] {"replicas=2|readyReplicas=2|availableReplicas=2", 1, false},
      new Object[] {"replicas=1|readyReplicas=1|availableReplicas=1", 3, false},
    };
  }

  @Test
  @Parameters(method = "statefulSetStatusParams")
  public void testCheckStatefulSetStatus_expectedReplicaCount(
      String kubectlStatus, int expectedReplicas, boolean expectedReady) {
    when(shellProcessHandler.run(anyList(), any(ShellProcessContext.class)))
        .thenReturn(ShellResponse.create(0, "statefulset1"))
        .thenReturn(ShellResponse.create(0, kubectlStatus));
    boolean status =
        kubernetesManager.checkStatefulSetStatus(
            new HashMap<>(), "test-ns", "test-release", expectedReplicas);
    assertEquals(expectedReady, status);
  }

  private static final String TWO_MASTER_PVCS_JSON =
      "{\"items\":[{\"metadata\":{\"name\":\"datadir0-yb-master-0\"}},"
          + "{\"metadata\":{\"name\":\"datadir0-yb-master-1\"}}]}";
  private static final String MASTER_0_PODS_JSON =
      "{\"items\":[{\"metadata\":{\"name\":\"yb-master-0\"},\"spec\":{\"volumes\":"
          + "[{\"name\":\"datadir0\",\"persistentVolumeClaim\":"
          + "{\"claimName\":\"datadir0-yb-master-0\"}}]}}]}";
  private static final String NO_PODS_JSON = "{\"items\":[]}";
  private static final List<List<String>> DELETE_MASTER_1_PVC =
      List.of(
          List.of("kubectl", "--namespace", "test-ns", "delete", "pvc", "datadir0-yb-master-1"));

  private void mockDeleteUnusedPVCsKubectl(String... stsStatuses) {
    mockDeleteUnusedPVCsKubectl(
        List.of(ShellResponse.create(0, "yb-master")),
        TWO_MASTER_PVCS_JSON,
        MASTER_0_PODS_JSON,
        stsStatuses);
  }

  // Answers the kubectl calls deleteUnusedPVCs makes. The StatefulSet listing and status calls
  // take their answers in order, the last one repeated.
  private void mockDeleteUnusedPVCsKubectl(
      List<ShellResponse> stsListResponses,
      String pvcsJson,
      String podsJson,
      String... stsStatuses) {
    List<ShellResponse> stsLists = new ArrayList<>(stsListResponses);
    List<String> statuses = new ArrayList<>(List.of(stsStatuses));
    when(shellProcessHandler.run(anyList(), any(ShellProcessContext.class)))
        .thenAnswer(
            invocation -> {
              List<String> cmd = invocation.getArgument(0);
              if (cmd.contains("statefulsets")) {
                return stsLists.size() > 1 ? stsLists.remove(0) : stsLists.get(0);
              } else if (cmd.contains("statefulset")) {
                return ShellResponse.create(
                    0, statuses.size() > 1 ? statuses.remove(0) : statuses.get(0));
              } else if (cmd.contains("delete")) {
                return ShellResponse.create(0, "deleted");
              } else if (cmd.contains("pvc")) {
                return ShellResponse.create(0, pvcsJson);
              } else if (cmd.contains("pods")) {
                return ShellResponse.create(0, podsJson);
              }
              throw new AssertionError("Unexpected command " + cmd);
            });
  }

  // The kubectl commands run so far that contain the given argument.
  private List<List<String>> kubectlCommands(String arg) {
    ArgumentCaptor<List<String>> captor = ArgumentCaptor.forClass(List.class);
    Mockito.verify(shellProcessHandler, Mockito.atLeastOnce())
        .run(captor.capture(), any(ShellProcessContext.class));
    return captor.getAllValues().stream()
        .filter(cmd -> cmd.contains(arg))
        .collect(Collectors.toList());
  }

  // PLAT-22918: a master that is briefly not ready (e.g. waiting for its volume to detach) must
  // not fail the shrink; GC waits for it and then deletes only the unused PVC.
  @Test
  public void testDeleteUnusedPVCs_waitsForStatefulSetReady() {
    kubernetesManager.statefulSetReadyPollSecs = 0;
    mockDeleteUnusedPVCsKubectl(
        "replicas=1|readyReplicas=|availableReplicas=",
        "replicas=1|readyReplicas=1|availableReplicas=1");
    kubernetesManager.deleteUnusedPVCs(
        new HashMap<>(), "test-ns", "test-release", "yb-master", true, 1, Duration.ofSeconds(120));
    assertEquals(DELETE_MASTER_1_PVC, kubectlCommands("delete"));
  }

  // PLAT-22918: a StatefulSet that never becomes ready fails with a readable error, deleting
  // nothing.
  @Test
  public void testDeleteUnusedPVCs_notReadyTimesOutWithoutDeleting() {
    kubernetesManager.statefulSetReadyPollSecs = 0;
    mockDeleteUnusedPVCsKubectl("replicas=1|readyReplicas=|availableReplicas=");
    RuntimeException thrown =
        assertThrows(
            RuntimeException.class,
            () ->
                kubernetesManager.deleteUnusedPVCs(
                    new HashMap<>(),
                    "test-ns",
                    "test-release",
                    "yb-master",
                    true,
                    1,
                    Duration.ofSeconds(0)));
    String message = thrown.getMessage();
    assertTrue(message, message.contains("Namespace: test-ns,"));
    assertTrue(
        message,
        message.contains("label selector: app.kubernetes.io/name=yb-master,release=test-release,"));
    assertTrue(message, message.contains("expected replicas: 1"));
    assertTrue(message, message.contains("readyReplicas=-1"));
    assertTrue(kubectlCommands("delete").isEmpty());
  }

  // PLAT-22918: an AZ with tservers but no masters has no master StatefulSet (the chart renders
  // none for 0 replicas). GC must not look for one; it deletes the leftover master PVCs.
  @Test
  public void testDeleteUnusedPVCs_zeroMastersSkipsStatefulSetCheck() {
    mockDeleteUnusedPVCsKubectl(
        List.of(ShellResponse.create(0, "")), TWO_MASTER_PVCS_JSON, NO_PODS_JSON);
    kubernetesManager.deleteUnusedPVCs(
        new HashMap<>(), "test-ns", "test-release", "yb-master", true, 0, Duration.ofSeconds(120));
    assertTrue(kubectlCommands("statefulsets").isEmpty());
    assertEquals(2, kubectlCommands("delete").size());
  }

  // PLAT-22918: a failing kubectl call, e.g. an API server that briefly times out, is retried
  // within the wait.
  @Test
  public void testDeleteUnusedPVCs_retriesKubectlError() {
    kubernetesManager.statefulSetReadyPollSecs = 0;
    mockDeleteUnusedPVCsKubectl(
        List.of(
            ShellResponse.create(
                1, "Unable to connect to the server: dial tcp 192.0.2.1:443: i/o timeout"),
            ShellResponse.create(0, "yb-master")),
        TWO_MASTER_PVCS_JSON,
        MASTER_0_PODS_JSON,
        "replicas=1|readyReplicas=1|availableReplicas=1");
    kubernetesManager.deleteUnusedPVCs(
        new HashMap<>(), "test-ns", "test-release", "yb-master", true, 1, Duration.ofSeconds(120));
    assertEquals(2, kubectlCommands("statefulsets").size());
    assertEquals(DELETE_MASTER_1_PVC, kubectlCommands("delete"));
  }

  // PLAT-22918: an error that keeps failing is retried for the whole wait, then reported.
  @Test
  public void testDeleteUnusedPVCs_kubectlErrorRetriedUntilTimeout() {
    kubernetesManager.statefulSetReadyPollSecs = 0;
    String kubectlError =
        "Unable to connect to the server: getting credentials: exec: executable"
            + " gke-gcloud-auth-plugin failed with exit code 1";
    mockDeleteUnusedPVCsKubectl(
        List.of(ShellResponse.create(1, kubectlError)),
        TWO_MASTER_PVCS_JSON,
        MASTER_0_PODS_JSON,
        "replicas=1|readyReplicas=1|availableReplicas=1");
    RuntimeException thrown =
        assertThrows(
            RuntimeException.class,
            () ->
                kubernetesManager.deleteUnusedPVCs(
                    new HashMap<>(),
                    "test-ns",
                    "test-release",
                    "yb-master",
                    true,
                    1,
                    Duration.ofSeconds(1)));
    assertTrue(
        thrown.getMessage(), thrown.getMessage().contains("StatefulSet not ready after 1 s"));
    assertTrue(thrown.getMessage(), thrown.getMessage().contains(kubectlError));
    assertTrue(kubectlCommands("statefulsets").size() > 1);
    assertTrue(kubectlCommands("delete").isEmpty());
  }

  // PLAT-22918: an aborted task stops the wait at once instead of being retried.
  @Test
  public void testDeleteUnusedPVCs_abortNotRetried() {
    kubernetesManager.statefulSetReadyPollSecs = 0;
    mockDeleteUnusedPVCsKubectl(
        List.of(ShellResponse.create(ShellResponse.ERROR_CODE_EXECUTION_CANCELLED, "")),
        TWO_MASTER_PVCS_JSON,
        MASTER_0_PODS_JSON,
        "replicas=1|readyReplicas=1|availableReplicas=1");
    assertThrows(
        CancellationException.class,
        () ->
            kubernetesManager.deleteUnusedPVCs(
                new HashMap<>(),
                "test-ns",
                "test-release",
                "yb-master",
                true,
                1,
                Duration.ofSeconds(1)));
    assertEquals(1, kubectlCommands("statefulsets").size());
    assertTrue(kubectlCommands("delete").isEmpty());
  }

  // PLAT-22918: a master pod missing from the listing must not have its live PVC deleted.
  @Test
  public void testDeleteUnusedPVCs_missingPodThrowsWithoutDeleting() {
    kubernetesManager.statefulSetReadyPollSecs = 0;
    mockDeleteUnusedPVCsKubectl(
        List.of(ShellResponse.create(0, "yb-master")),
        TWO_MASTER_PVCS_JSON,
        NO_PODS_JSON,
        "replicas=1|readyReplicas=1|availableReplicas=1");
    RuntimeException thrown =
        assertThrows(
            RuntimeException.class,
            () ->
                kubernetesManager.deleteUnusedPVCs(
                    new HashMap<>(),
                    "test-ns",
                    "test-release",
                    "yb-master",
                    true,
                    1,
                    Duration.ofSeconds(120)));
    assertTrue(thrown.getMessage(), thrown.getMessage().contains("Found 0 of 1 pods"));
    assertTrue(kubectlCommands("delete").isEmpty());
  }

  // PLAT-21834: When the label selector matches no StatefulSet (e.g. querying yb-master on a
  // read-only cluster, which has no master StatefulSets), the label query returns an empty
  // string. Previously "".split(" ") produced {""} which slipped past the length check and led to
  // `kubectl get statefulset ""` failing with "resource name may not be empty". Verify we now fail
  // fast with a clear error instead.
  @Test
  public void testCheckStatefulSetStatus_emptyOutput_throws() {
    ShellResponse emptyResponse = ShellResponse.create(0, "");
    Map<String, String> testConfig = new HashMap<String, String>();
    when(shellProcessHandler.run(anyList(), any(ShellProcessContext.class)))
        .thenReturn(emptyResponse);
    RuntimeException thrown =
        assertThrows(
            RuntimeException.class,
            () ->
                kubernetesManager.checkStatefulSetStatus(testConfig, "test-ns", "test-release", 3));
    assertTrue(thrown.getMessage().contains("No StatefulSets found"));
    // Only the label query should have run; we must not attempt the second per-name lookup with an
    // empty resource name.
    Mockito.verify(shellProcessHandler, times(1)).run(anyList(), any(ShellProcessContext.class));
  }

  // PLAT-21834: Whitespace-only output should also be treated as "no StatefulSet found".
  @Test
  public void testCheckStatefulSetStatus_whitespaceOutput_throws() {
    ShellResponse whitespaceResponse = ShellResponse.create(0, "   ");
    Map<String, String> testConfig = new HashMap<String, String>();
    when(shellProcessHandler.run(anyList(), any(ShellProcessContext.class)))
        .thenReturn(whitespaceResponse);
    RuntimeException thrown =
        assertThrows(
            RuntimeException.class,
            () ->
                kubernetesManager.checkStatefulSetStatus(testConfig, "test-ns", "test-release", 3));
    assertTrue(thrown.getMessage().contains("No StatefulSets found"));
  }

  private void setupUniverse() {
    kubernetesProvider.setConfigMap(ImmutableMap.of("KUBECONFIG", "test"));
    kubernetesProvider.save();
    Region r = Region.create(kubernetesProvider, "region-1", "PlacementRegion-1", "default-image");
    AvailabilityZone az = AvailabilityZone.createOrThrow(r, "az-1", "PlacementAZ-1", "subnet-1");
    InstanceType i =
        InstanceType.upsert(
            kubernetesProvider.getUuid(),
            "c3.xlarge",
            10,
            5.5,
            new InstanceType.InstanceTypeDetails());
    UniverseDefinitionTaskParams.UserIntent userIntent =
        getTestUserIntent(r, kubernetesProvider, i, 3);
    userIntent.replicationFactor = 3;
    userIntent.masterGFlags = new HashMap<>();
    userIntent.tserverGFlags = new HashMap<>();
    userIntent.universeName = "demo-universe";
    userIntent.ybSoftwareVersion = "1.0.0";
    universe = createUniverse("test-universe", defaultCustomer.getId());
    universe =
        Universe.saveDetails(
            universe.getUniverseUUID(),
            ApiUtils.mockUniverseUpdater(userIntent, "demo-universe", false /* setMasters */));
    UniverseDefinitionTaskParams.UserIntent userIntentReadReplica = userIntent.clone();
    PlacementInfo pi = new PlacementInfo();
    PlacementInfoUtil.addPlacementZone(az.getUuid(), pi, 1, 1, false);
    universe =
        Universe.saveDetails(
            universe.getUniverseUUID(),
            ApiUtils.mockUniverseUpdaterWithReadReplica(userIntentReadReplica, pi));
    universe =
        Universe.saveDetails(
            universe.getUniverseUUID(),
            (universe) -> {
              UniverseDefinitionTaskParams universeDetails = universe.getUniverseDetails();
              universeDetails.useNewHelmNamingStyle = true;
              universe.setUniverseDetails(universeDetails);
            },
            false);

    universe = Universe.getOrBadRequest(universe.getUniverseUUID());
    universe.updateConfig(
        ImmutableMap.of(Universe.HELM2_LEGACY, Universe.HelmLegacy.V3.toString()));
    universe.save();
  }

  private void setupUniverseMultiAZ() {
    Region r = Region.create(kubernetesProvider, "region-1", "PlacementRegion-1", "default-image");
    AvailabilityZone az1 = AvailabilityZone.createOrThrow(r, "az-1", "PlacementAZ-1", "subnet-1");
    AvailabilityZone az2 = AvailabilityZone.createOrThrow(r, "az-2", "PlacementAZ-2", "subnet-2");
    AvailabilityZone az3 = AvailabilityZone.createOrThrow(r, "az-3", "PlacementAZ-3", "subnet-3");

    String nodePrefix1 = String.format("%s-%s", "demo-universe", az1.getCode());
    String nodePrefix2 = String.format("%s-%s", "demo-universe", az2.getCode());
    String nodePrefix3 = String.format("%s-%s", "demo-universe", az3.getCode());
    String ns1 = nodePrefix1;
    String ns2 = nodePrefix2;
    String ns3 = nodePrefix3;
    az1.updateConfig(ImmutableMap.of("KUBECONFIG", "test-kc-" + 1, "KUBENAMESPACE", ns1));
    az1.save();
    az2.updateConfig(ImmutableMap.of("KUBECONFIG", "test-kc-" + 2, "KUBENAMESPACE", ns2));
    az2.save();
    az3.updateConfig(ImmutableMap.of("KUBECONFIG", "test-kc-" + 3, "KUBENAMESPACE", ns3));
    az3.save();
    InstanceType i =
        InstanceType.upsert(
            kubernetesProvider.getUuid(),
            "c3.xlarge",
            10,
            5.5,
            new InstanceType.InstanceTypeDetails());
    UniverseDefinitionTaskParams.UserIntent userIntent =
        getTestUserIntent(r, kubernetesProvider, i, 3);
    userIntent.replicationFactor = 3;
    userIntent.masterGFlags = new HashMap<>();
    userIntent.tserverGFlags = new HashMap<>();
    userIntent.universeName = "demo-universe";
    userIntent.ybSoftwareVersion = "1.0.0";
    universe = createUniverse("test-universe", defaultCustomer.getId());
    universe =
        Universe.saveDetails(
            universe.getUniverseUUID(),
            (universe) -> {
              UniverseDefinitionTaskParams universeDetails = universe.getUniverseDetails();
              universeDetails.useNewHelmNamingStyle = true;
              universe.setUniverseDetails(universeDetails);
            },
            false);
    universe =
        Universe.saveDetails(
            universe.getUniverseUUID(),
            ApiUtils.mockUniverseUpdater(userIntent, "demo-universe", false /* setMasters */));
    UniverseDefinitionTaskParams.UserIntent userIntentReadReplica = userIntent.clone();
    PlacementInfo pi = new PlacementInfo();
    for (AvailabilityZone a : r.getAllZones()) {
      PlacementInfoUtil.addPlacementZone(a.getUuid(), pi, 1, 1, false);
    }
    universe =
        Universe.saveDetails(
            universe.getUniverseUUID(),
            ApiUtils.mockUniverseUpdaterWithReadReplica(userIntentReadReplica, pi));
    universe.updateConfig(
        ImmutableMap.of(Universe.HELM2_LEGACY, Universe.HelmLegacy.V3.toString()));
    universe.save();
  }

  // Each AZ applies its own policy file, so every PDB is applied once to each namespace.
  private void validatePDBApplyCommand(List<String> policyFiles, List<String> namespaceList) {
    List<List<String>> capturedCommands = command.getAllValues();
    assertEquals(policyFiles.size(), capturedCommands.size());
    Map<String, Set<String>> namespacesPerPdb = new HashMap<>();
    for (List<String> c : capturedCommands) {
      assertEquals(6, c.size());
      assertEquals(ImmutableList.of("kubectl", "apply", "-f"), c.subList(0, 3));
      assertTrue(policyFiles.contains(c.get(3)));
      assertEquals("--namespace", c.get(4));
      String pdb =
          ImmutableList.of("primary-master", "primary-tserver", "replica-tserver").stream()
              .filter(c.get(3)::contains)
              .findFirst()
              .orElseThrow();
      assertTrue(namespacesPerPdb.computeIfAbsent(pdb, k -> new HashSet<>()).add(c.get(5)));
    }
    assertEquals(3, namespacesPerPdb.size());
    namespacesPerPdb.values().forEach(ns -> assertEquals(new HashSet<>(namespaceList), ns));
  }

  private void validatePolicyFiles(Universe universe, List<String> policyFiles) {
    for (String policyFile : policyFiles) {
      ServerType serverType =
          policyFile.contains("master") ? ServerType.MASTER : ServerType.TSERVER;
      ClusterType clusterType =
          policyFile.contains("primary") ? ClusterType.PRIMARY : ClusterType.ASYNC;

      List<UniverseDefinitionTaskParams.Cluster> clusters =
          universe.getUniverseDetails().getClusterByType(clusterType);
      UniverseDefinitionTaskParams.Cluster cluster = clusters.isEmpty() ? null : clusters.get(0);

      Provider provider = Util.getSingleProvider(cluster);
      Set<String> helmReleaseNames = new HashSet<>();
      boolean isMultiAZ = PlacementInfoUtil.isMultiAZ(provider);
      for (NodeDetails node : universe.getNodesInCluster(cluster.uuid)) {
        AvailabilityZone az = AvailabilityZone.getOrBadRequest(node.azUuid);
        String helmRelease =
            KubernetesUtil.getHelmReleaseName(
                isMultiAZ,
                universe.getUniverseDetails().nodePrefix,
                universe.getName(),
                az.getCode(),
                cluster.clusterType == ClusterType.ASYNC,
                universe.getUniverseDetails().useNewHelmNamingStyle);
        helmReleaseNames.add(helmRelease);
      }

      try (FileInputStream inputStream = new FileInputStream(policyFile)) {
        Yaml yaml = new Yaml();
        Map<String, Object> obj = yaml.load(inputStream);
        assertEquals("policy/v1", obj.get("apiVersion"));
        assertEquals("PodDisruptionBudget", obj.get("kind"));
        Map<String, Object> metadata = (Map<String, Object>) obj.get("metadata");
        assertEquals(
            String.format(
                "%s-%s-%s-pdb",
                universe.getName(),
                cluster.clusterType.equals(ClusterType.PRIMARY) ? "primary" : "replica",
                serverType.toString().toLowerCase()),
            metadata.get("name").toString());
        Map<String, Object> spec = (Map<String, Object>) obj.get("spec");
        assertEquals(cluster.userIntent.replicationFactor / 2, spec.get("maxUnavailable"));
        Map<String, Object> selector = (Map<String, Object>) spec.get("selector");
        Map<String, Object> matchLabels = (Map<String, Object>) selector.get("matchLabels");
        assertEquals(
            String.format("yb-%s", serverType.toString().toLowerCase()),
            matchLabels.get("app.kubernetes.io/name").toString());
        List<Object> matchExpressions = (List<Object>) selector.get("matchExpressions");
        Map<String, Object> matchExpression = (Map<String, Object>) matchExpressions.get(0);
        assertEquals("release", matchExpression.get("key"));
        assertEquals("In", matchExpression.get("operator"));
        List<String> values = (List<String>) matchExpression.get("values");
        assertEquals(helmReleaseNames.size(), values.size());
        for (String helmRelease : helmReleaseNames) {
          assertTrue(values.contains(helmRelease));
        }
      } catch (IOException e) {
        e.printStackTrace();
        fail();
      }
    }
  }

  @Test
  public void testCreatePodDisruptionBudget() {
    setupUniverse();
    List<String> policyFiles = new ArrayList<>();
    when(fileHelperService.createTempFile(anyString(), anyString()))
        .thenAnswer(
            i -> {
              String fileName = i.getArgument(0);
              String fileExtension = i.getArgument(1);
              Path path = Files.createTempFile(Paths.get("/tmp"), fileName, fileExtension);
              policyFiles.add(path.toString());
              return path;
            });
    ShellResponse response = ShellResponse.create(0, "{}");
    when(shellProcessHandler.run(anyList(), any(ShellProcessContext.class))).thenReturn(response);
    kubernetesManager.createPodDisruptionBudget(universe);
    Mockito.verify(shellProcessHandler, times(3)).run(command.capture(), context.capture());
    assertEquals(3, policyFiles.size());
    validatePolicyFiles(universe, policyFiles);
    validatePDBApplyCommand(policyFiles, ImmutableList.of("demo-universe"));
  }

  @Test
  public void testCreatePodDisruptionBudgetGetsHelmCommonLabels() throws IOException {
    setupUniverse();
    universe.updateConfig(ImmutableMap.of(Universe.LABEL_K8S_RESOURCES, "true"));
    universe.save();
    // Only the primary cluster's overrides apply, read replica included, as in helm.
    universe =
        Universe.saveDetails(
            universe.getUniverseUUID(),
            u -> {
              UniverseDefinitionTaskParams details = u.getUniverseDetails();
              details.getPrimaryCluster().userIntent.universeOverrides =
                  "commonLabels:\n  env: universe\n";
              u.setUniverseDetails(details);
            },
            false);
    List<String> policyFiles = new ArrayList<>();
    when(fileHelperService.createTempFile(anyString(), anyString()))
        .thenAnswer(
            i -> {
              Path path = Files.createTempFile(Paths.get("/tmp"), i.getArgument(0), ".yml");
              policyFiles.add(path.toString());
              return path;
            });
    when(shellProcessHandler.run(anyList(), any(ShellProcessContext.class)))
        .thenReturn(ShellResponse.create(0, "{}"));

    kubernetesManager.createPodDisruptionBudget(universe);

    assertEquals(3, policyFiles.size());
    AvailabilityZone az = AvailabilityZone.getByCode(kubernetesProvider, "az-1");
    for (String policyFile : policyFiles) {
      Map<String, Object> pdb = new Yaml().load(Files.readString(Path.of(policyFile)));
      assertEquals(
          policyFile,
          ImmutableMap.of(
              "env", "universe",
              "yugabyte.io/universe-name", "demo-universe",
              "app.kubernetes.io/part-of", "demo-universe",
              "yugabyte.io/zone", az.getCode()),
          ((Map<String, Object>) pdb.get("metadata")).get("labels"));
    }
  }

  // Runs the manager call with the shell mocked, handing each kubectl command and the manifest it
  // applies, read while the command runs since some manifests are deleted right after.
  private List<Map<String, Object>> captureManifests(
      Runnable call, ShellResponse response, List<List<String>> commands) {
    List<Map<String, Object>> manifests = new ArrayList<>();
    when(fileHelperService.createTempFile(anyString(), anyString()))
        .thenAnswer(i -> Files.createTempFile(Paths.get("/tmp"), i.getArgument(0), ".yml"));
    when(shellProcessHandler.run(anyList(), any(ShellProcessContext.class)))
        .thenAnswer(
            i -> {
              List<String> cmd = i.getArgument(0);
              commands.add(cmd);
              manifests.add(
                  new Yaml().load(Files.readString(Path.of(cmd.get(cmd.indexOf("-f") + 1)))));
              return response;
            });
    call.run();
    return manifests;
  }

  @SuppressWarnings("unchecked")
  private static Object labelsOf(Map<String, Object> manifest) {
    return ((Map<String, Object>) manifest.get("metadata")).get("labels");
  }

  @Test
  public void testCreateNamespaceWithLabels() {
    List<List<String>> commands = new ArrayList<>();
    List<Map<String, Object>> manifests =
        captureManifests(
            () ->
                kubernetesManager.createNamespace(
                    configProvider, "demo-ns", ImmutableMap.of("env", "universe")),
            ShellResponse.create(0, ""),
            commands);
    assertEquals(
        ImmutableList.of("kubectl", "apply", "-f", "--server-side"),
        ImmutableList.of(
            commands.get(0).get(0),
            commands.get(0).get(1),
            commands.get(0).get(2),
            commands.get(0).get(4)));
    assertEquals("Namespace", manifests.get(0).get("kind"));
    assertEquals(ImmutableMap.of("env", "universe"), labelsOf(manifests.get(0)));
  }

  @Test
  public void testApplySecretAddsLabelsAndDeletesTheCopy() throws IOException {
    Path pullSecret = Files.createTempFile("pull-secret", ".yml");
    Files.writeString(
        pullSecret,
        "apiVersion: v1\n"
            + "kind: Secret\n"
            + "metadata:\n"
            + "  name: registry\n"
            + "  labels:\n"
            + "    team: from-file\n"
            + "type: kubernetes.io/dockerconfigjson\n"
            + "data:\n"
            + "  .dockerconfigjson: e30=\n");
    try {
      List<List<String>> commands = new ArrayList<>();
      List<Map<String, Object>> manifests =
          captureManifests(
              () ->
                  kubernetesManager.applySecret(
                      configProvider,
                      "demo-ns",
                      pullSecret.toString(),
                      ImmutableMap.of("team", "db", "env", "universe")),
              ShellResponse.create(0, ""),
              commands);
      List<String> cmd = commands.get(0);
      String labeledCopy = cmd.get(3);
      assertEquals(
          ImmutableList.of(
              "kubectl", "apply", "-f", labeledCopy, "--namespace", "demo-ns", "--server-side"),
          cmd);
      assertFalse(labeledCopy.equals(pullSecret.toString()));
      assertFalse("the copy holds credentials", new File(labeledCopy).exists());
      assertEquals("registry", ((Map<?, ?>) manifests.get(0).get("metadata")).get("name"));
      assertEquals("e30=", ((Map<?, ?>) manifests.get(0).get("data")).get(".dockerconfigjson"));
      assertEquals(
          ImmutableMap.of("team", "from-file", "env", "universe"), labelsOf(manifests.get(0)));
    } finally {
      Files.deleteIfExists(pullSecret);
    }
  }

  @Test
  public void testDbNamespaceExistsDryRunsALabeledSecret() {
    List<List<String>> commands = new ArrayList<>();
    AtomicBoolean exists = new AtomicBoolean();
    List<Map<String, Object>> manifests =
        captureManifests(
            () ->
                exists.set(
                    kubernetesManager.dbNamespaceExists(
                        configProvider, "demo-ns", ImmutableMap.of("team", "platform"))),
            ShellResponse.create(0, ""),
            commands);
    assertTrue(exists.get());
    List<String> cmd = commands.get(0);
    assertEquals(
        ImmutableList.of(
            "kubectl", "create", "-f", cmd.get(3), "-n", "demo-ns", "--dry-run=server"),
        cmd);
    assertFalse(new File(cmd.get(3)).exists());
    assertEquals("Secret", manifests.get(0).get("kind"));
    assertTrue(
        ((Map<?, ?>) manifests.get(0).get("metadata"))
            .get("name")
            .toString()
            .startsWith("ns-check-"));
    assertEquals(ImmutableMap.of("team", "platform"), labelsOf(manifests.get(0)));
  }

  @Test
  public void testDbNamespaceExistsParsesKubectlCreateErrors() {
    List<List<String>> commands = new ArrayList<>();
    AtomicBoolean exists = new AtomicBoolean(true);
    captureManifests(
        () -> exists.set(kubernetesManager.dbNamespaceExists(configProvider, "demo-ns", Map.of())),
        ShellResponse.create(
            1,
            "Error from server (NotFound): error when creating \"/tmp/x-ns-check.yml\":"
                + " namespaces \"demo-ns\" not found"),
        commands);
    assertFalse(exists.get());

    RuntimeException e =
        assertThrows(
            RuntimeException.class,
            () ->
                captureManifests(
                    () -> kubernetesManager.dbNamespaceExists(configProvider, "demo-ns", Map.of()),
                    ShellResponse.create(
                        1,
                        "Error from server (Forbidden): error when creating \"/tmp/x.yml\":"
                            + " secrets is forbidden: User \"yba\" cannot create resource"),
                    commands));
    assertTrue(e.getMessage().contains("secrets is forbidden"));
  }

  @Test
  public void testCreatePodDisruptionBudgetForMultiAZUniverse() {
    setupUniverseMultiAZ();
    List<String> policyFiles = new ArrayList<>();
    when(fileHelperService.createTempFile(anyString(), anyString()))
        .thenAnswer(
            i -> {
              String fileName = i.getArgument(0);
              String fileExtension = i.getArgument(1);
              Path path = Files.createTempFile(Paths.get("/tmp"), fileName, fileExtension);
              policyFiles.add(path.toString());
              return path;
            });
    ShellResponse response = ShellResponse.create(0, "{}");
    when(shellProcessHandler.run(anyList(), any(ShellProcessContext.class))).thenReturn(response);
    kubernetesManager.createPodDisruptionBudget(universe);
    Mockito.verify(shellProcessHandler, times(9)).run(command.capture(), context.capture());
    List<String> namespaceList =
        ImmutableList.of("demo-universe-az-1", "demo-universe-az-2", "demo-universe-az-3");
    assertEquals(9, policyFiles.size());
    validatePolicyFiles(universe, policyFiles);
    validatePDBApplyCommand(policyFiles, namespaceList);
  }

  private void validateDeletePDBCommand(Universe universe, List<String> namespaceList) {
    List<List<String>> expectedShellCommands = new ArrayList<>();
    for (String namespace : namespaceList) {
      for (Cluster cluster : universe.getUniverseDetails().clusters) {
        for (ServerType serverType : ImmutableList.of(ServerType.MASTER, ServerType.TSERVER)) {
          if (serverType.equals(ServerType.MASTER)
              && cluster.clusterType.equals(ClusterType.ASYNC)) {
            continue;
          }
          expectedShellCommands.add(
              ImmutableList.of(
                  "kubectl",
                  "delete",
                  "pdb",
                  String.format(
                      "%s-%s-%s-pdb",
                      universe.getName(),
                      cluster.clusterType.equals(ClusterType.PRIMARY) ? "primary" : "replica",
                      serverType.toString().toLowerCase()),
                  "--namespace",
                  namespace,
                  "--ignore-not-found"));
        }
      }
    }
    List<String> capturedCommands =
        command.getAllValues().stream().map(c -> String.join(" ", c)).collect(Collectors.toList());
    List<String> expectedCommands =
        expectedShellCommands.stream().map(c -> String.join(" ", c)).collect(Collectors.toList());
    assertEquals(expectedCommands.size(), capturedCommands.size());
    for (String expectedCommand : expectedCommands) {
      assertTrue(capturedCommands.contains(expectedCommand));
    }
  }

  @Test
  public void testDeletePodDisruptionBudget() {
    setupUniverse();
    ShellResponse response = ShellResponse.create(0, "{}");
    when(shellProcessHandler.run(anyList(), any(ShellProcessContext.class))).thenReturn(response);
    kubernetesManager.deletePodDisruptionBudget(universe);
    Mockito.verify(shellProcessHandler, times(3)).run(command.capture(), context.capture());
    validateDeletePDBCommand(universe, ImmutableList.of("demo-universe"));
  }

  @Test
  public void testDeletePodDisruptionBudgetInMultiAZUniverse() {
    setupUniverseMultiAZ();
    ShellResponse response = ShellResponse.create(0, "{}");
    when(shellProcessHandler.run(anyList(), any(ShellProcessContext.class))).thenReturn(response);
    kubernetesManager.deletePodDisruptionBudget(universe);
    Mockito.verify(shellProcessHandler, times(9)).run(command.capture(), context.capture());
    List<String> namespaceList =
        ImmutableList.of("demo-universe-az-1", "demo-universe-az-2", "demo-universe-az-3");
    validateDeletePDBCommand(universe, namespaceList);
  }

  private void setupKubernetesManagerForHelmTests() {
    // Set parent class fields (KubernetesManager) using reflection since ShellKubernetesManager
    // has private fields with the same names that hide the parent fields
    try {
      Class<?> parentClass = KubernetesManager.class;
      java.lang.reflect.Field appConfigField = parentClass.getDeclaredField("appConfig");
      appConfigField.setAccessible(true);
      appConfigField.set(kubernetesManager, mockAppConfig);

      java.lang.reflect.Field confGetterField = parentClass.getDeclaredField("confGetter");
      confGetterField.setAccessible(true);
      confGetterField.set(kubernetesManager, mockConfGetter);

      java.lang.reflect.Field releaseManagerField = parentClass.getDeclaredField("releaseManager");
      releaseManagerField.setAccessible(true);
      releaseManagerField.set(kubernetesManager, releaseManager);

      java.lang.reflect.Field shellProcessHandlerField =
          parentClass.getDeclaredField("shellProcessHandler");
      shellProcessHandlerField.setAccessible(true);
      shellProcessHandlerField.set(kubernetesManager, shellProcessHandler);

      java.lang.reflect.Field fileHelperServiceField =
          parentClass.getDeclaredField("fileHelperService");
      fileHelperServiceField.setAccessible(true);
      fileHelperServiceField.set(kubernetesManager, fileHelperService);
    } catch (Exception e) {
      throw new RuntimeException("Failed to set up KubernetesManager fields", e);
    }
  }

  @Test
  public void testHelmInstallWithCommonLabels() throws IOException {
    // Create a temporary override file with commonLabels
    Path overrideFile = Files.createTempFile("test-overrides", ".yml");
    String yamlContent =
        "commonLabels:\n"
            + "  environment: production\n"
            + "  team: platform\n"
            + "  cost-center: data-infra\n"
            + "replicas: 3\n";
    Files.write(overrideFile, yamlContent.getBytes());

    // Create a dummy helm chart file for versions < 2.8.0.0
    File helmChartFile = new File(TMP_CHART_PATH, "yugabyte-2.7-helm-legacy.tar.gz");
    helmChartFile.getParentFile().mkdirs();
    helmChartFile.createNewFile();

    try {
      setupKubernetesManagerForHelmTests();
      // Mock helm list to return empty (no existing release)
      ShellResponse listResponse = ShellResponse.create(0, "");
      // Mock helm install response
      ShellResponse installResponse = ShellResponse.create(0, "Release installed");
      // Mock the 5-parameter run method that execCommand uses
      when(shellProcessHandler.run(
              anyList(),
              anyMap(),
              anyBoolean(),
              anyString(),
              any(RedactingService.RedactionTarget.class)))
          .thenReturn(listResponse)
          .thenReturn(installResponse);

      // Mock getHelmPackagePath - we need to set up a release
      when(mockAppConfig.getString("yb.helm.packagePath")).thenReturn(TMP_CHART_PATH);
      when(mockConfGetter.getConfForScope(any(Universe.class), any())).thenReturn(300L); // timeout

      kubernetesManager.helmInstall(
          universe.getUniverseUUID(),
          "2.7.0.0-b1", // Use version < 2.8.0.0 to use legacy chart
          configProvider,
          defaultProvider.getUuid(),
          "demo-universe",
          "demo-namespace",
          overrideFile.toString());

      // Verify helm install was called with --labels flag
      // Note: execCommand uses the 5-parameter run method
      ArgumentCaptor<List<String>> commandCaptor = ArgumentCaptor.forClass(List.class);
      ArgumentCaptor<Map<String, String>> configCaptor = ArgumentCaptor.forClass(Map.class);
      Mockito.verify(shellProcessHandler, times(3))
          .run(
              commandCaptor.capture(),
              configCaptor.capture(),
              anyBoolean(),
              anyString(),
              any(RedactingService.RedactionTarget.class));
      List<List<String>> allCommands = commandCaptor.getAllValues();
      // Calls are: helm status, helm list, helm install.
      List<String> installCommand = allCommands.get(2);
      assertTrue(
          "helm install command should contain --labels flag", installCommand.contains("--labels"));
      int labelsIndex = installCommand.indexOf("--labels");
      assertTrue("--labels flag should have a value", labelsIndex < installCommand.size() - 1);
      String labelsValue = installCommand.get(labelsIndex + 1);
      assertTrue(
          "Labels should contain environment=production",
          labelsValue.contains("environment=production"));
      assertTrue("Labels should contain team=platform", labelsValue.contains("team=platform"));
      assertTrue(
          "Labels should contain cost-center=data-infra",
          labelsValue.contains("cost-center=data-infra"));
    } finally {
      Files.deleteIfExists(overrideFile);
      helmChartFile.delete();
    }
  }

  @Test
  public void testHelmInstallWithoutCommonLabels() throws IOException {
    // Create a temporary override file without commonLabels
    Path overrideFile = Files.createTempFile("test-overrides", ".yml");
    String yamlContent = "replicas: 3\n" + "resources:\n" + "  limits:\n" + "    memory: 2Gi\n";
    Files.write(overrideFile, yamlContent.getBytes());

    // Create a dummy helm chart file for versions < 2.8.0.0
    File helmChartFile = new File(TMP_CHART_PATH, "yugabyte-2.7-helm-legacy.tar.gz");
    helmChartFile.getParentFile().mkdirs();
    helmChartFile.createNewFile();

    try {
      setupKubernetesManagerForHelmTests();
      // Mock helm list to return empty (no existing release)
      ShellResponse listResponse = ShellResponse.create(0, "");
      // Mock helm install response
      ShellResponse installResponse = ShellResponse.create(0, "Release installed");
      // Mock the 5-parameter run method that execCommand uses
      when(shellProcessHandler.run(
              anyList(),
              anyMap(),
              anyBoolean(),
              anyString(),
              any(RedactingService.RedactionTarget.class)))
          .thenReturn(listResponse)
          .thenReturn(installResponse);

      // Mock getHelmPackagePath
      when(mockAppConfig.getString("yb.helm.packagePath")).thenReturn(TMP_CHART_PATH);
      when(mockConfGetter.getConfForScope(any(Universe.class), any())).thenReturn(300L);

      kubernetesManager.helmInstall(
          universe.getUniverseUUID(),
          "2.7.0.0-b1", // Use version < 2.8.0.0 to use legacy chart
          configProvider,
          defaultProvider.getUuid(),
          "demo-universe",
          "demo-namespace",
          overrideFile.toString());

      // Verify helm install was called without --labels flag
      // Note: execCommand uses the 5-parameter run method
      ArgumentCaptor<List<String>> commandCaptor = ArgumentCaptor.forClass(List.class);
      Mockito.verify(shellProcessHandler, times(3))
          .run(
              commandCaptor.capture(),
              anyMap(),
              anyBoolean(),
              anyString(),
              any(RedactingService.RedactionTarget.class));
      List<List<String>> allCommands = commandCaptor.getAllValues();
      List<String> installCommand = allCommands.get(2);
      assertTrue(
          "helm install command should not contain --labels flag when no commonLabels present",
          !installCommand.contains("--labels"));
    } finally {
      Files.deleteIfExists(overrideFile);
      helmChartFile.delete();
    }
  }

  @Test
  public void testHelmUpgradeWithCommonLabels() throws IOException {
    // Create a temporary override file with commonLabels
    Path overrideFile = Files.createTempFile("test-overrides", ".yml");
    String yamlContent =
        "commonLabels:\n" + "  environment: staging\n" + "  version: 2.0\n" + "replicas: 5\n";
    Files.write(overrideFile, yamlContent.getBytes());

    // Create a dummy helm chart file for versions < 2.8.0.0
    File helmChartFile = new File(TMP_CHART_PATH, "yugabyte-2.7-helm-legacy.tar.gz");
    helmChartFile.getParentFile().mkdirs();
    helmChartFile.createNewFile();

    try {
      setupKubernetesManagerForHelmTests();
      // Mock helm template response (called before upgrade)
      ShellResponse templateResponse = ShellResponse.create(0, "template output");
      // Mock kubectl diff response (diff also uses KubernetesManager's execCommand)
      ShellResponse diffResponse = ShellResponse.create(0, "");
      // Mock helm upgrade response
      ShellResponse upgradeResponse = ShellResponse.create(0, "Release upgraded");
      // Mock the 5-parameter run method for helmTemplate, diff, and helmUpgrade (all in
      // KubernetesManager)
      when(shellProcessHandler.run(
              anyList(),
              anyMap(),
              anyBoolean(),
              anyString(),
              any(RedactingService.RedactionTarget.class)))
          .thenReturn(templateResponse)
          .thenReturn(diffResponse)
          .thenReturn(upgradeResponse);

      // Mock fileHelperService for template output
      Path templateOutputFile = Files.createTempFile("helm-template", ".output");
      when(fileHelperService.createTempFile("helm-template", ".output"))
          .thenReturn(templateOutputFile);

      // Mock getHelmPackagePath
      when(mockAppConfig.getString("yb.helm.packagePath")).thenReturn(TMP_CHART_PATH);
      when(mockConfGetter.getConfForScope(any(Universe.class), any())).thenReturn(300L);

      kubernetesManager.helmUpgrade(
          universe.getUniverseUUID(),
          "2.7.0.0-b1", // Use version < 2.8.0.0 to use legacy chart
          configProvider,
          "demo-universe",
          "demo-namespace",
          overrideFile.toString());

      // Verify helm upgrade was called with --labels flag
      // Note: helmTemplate, diff, and helmUpgrade all use the 5-parameter run method
      ArgumentCaptor<List<String>> commandCaptor = ArgumentCaptor.forClass(List.class);
      Mockito.verify(shellProcessHandler, times(3))
          .run(
              commandCaptor.capture(),
              anyMap(),
              anyBoolean(),
              anyString(),
              any(RedactingService.RedactionTarget.class));
      List<List<String>> allCommands = commandCaptor.getAllValues();
      // The third call should be helm upgrade (first is helm template, second is kubectl diff)
      List<String> upgradeCommand = allCommands.get(2);
      assertTrue(
          "helm upgrade command should contain --labels flag", upgradeCommand.contains("--labels"));
      int labelsIndex = upgradeCommand.indexOf("--labels");
      String labelsValue = upgradeCommand.get(labelsIndex + 1);
      assertTrue(
          "Labels should contain environment=staging", labelsValue.contains("environment=staging"));
      assertTrue("Labels should contain version=2.0", labelsValue.contains("version=2.0"));
    } finally {
      Files.deleteIfExists(overrideFile);
      helmChartFile.delete();
    }
  }

  @Test
  public void testHelmInstallWithCommonLabelsNonStringValues() throws IOException {
    // Create a temporary override file with commonLabels containing non-string values
    Path overrideFile = Files.createTempFile("test-overrides", ".yml");
    String yamlContent =
        "commonLabels:\n"
            + "  environment: production\n"
            + "  replicas: 3\n"
            + "  enabled: true\n"
            + "  priority: 1\n";
    Files.write(overrideFile, yamlContent.getBytes());

    // Create a dummy helm chart file for versions < 2.8.0.0
    File helmChartFile = new File(TMP_CHART_PATH, "yugabyte-2.7-helm-legacy.tar.gz");
    helmChartFile.getParentFile().mkdirs();
    helmChartFile.createNewFile();

    try {
      setupKubernetesManagerForHelmTests();
      // Mock helm list to return empty (no existing release)
      ShellResponse listResponse = ShellResponse.create(0, "");
      // Mock helm install response
      ShellResponse installResponse = ShellResponse.create(0, "Release installed");
      // Mock the 5-parameter run method that execCommand uses
      when(shellProcessHandler.run(
              anyList(),
              anyMap(),
              anyBoolean(),
              anyString(),
              any(RedactingService.RedactionTarget.class)))
          .thenReturn(listResponse)
          .thenReturn(installResponse);

      // Mock getHelmPackagePath
      when(mockAppConfig.getString("yb.helm.packagePath")).thenReturn(TMP_CHART_PATH);
      when(mockConfGetter.getConfForScope(any(Universe.class), any())).thenReturn(300L);

      kubernetesManager.helmInstall(
          universe.getUniverseUUID(),
          "2.7.0.0-b1", // Use version < 2.8.0.0 to use legacy chart
          configProvider,
          defaultProvider.getUuid(),
          "demo-universe",
          "demo-namespace",
          overrideFile.toString());

      // Verify helm install was called with --labels flag containing converted values
      // Note: execCommand uses the 5-parameter run method
      ArgumentCaptor<List<String>> commandCaptor = ArgumentCaptor.forClass(List.class);
      Mockito.verify(shellProcessHandler, times(3))
          .run(
              commandCaptor.capture(),
              anyMap(),
              anyBoolean(),
              anyString(),
              any(RedactingService.RedactionTarget.class));
      List<List<String>> allCommands = commandCaptor.getAllValues();
      List<String> installCommand = allCommands.get(2);
      assertTrue(
          "helm install command should contain --labels flag", installCommand.contains("--labels"));
      int labelsIndex = installCommand.indexOf("--labels");
      String labelsValue = installCommand.get(labelsIndex + 1);
      assertTrue(
          "Labels should contain environment=production",
          labelsValue.contains("environment=production"));
      assertTrue("Labels should contain replicas=3", labelsValue.contains("replicas=3"));
      assertTrue("Labels should contain enabled=true", labelsValue.contains("enabled=true"));
      assertTrue("Labels should contain priority=1", labelsValue.contains("priority=1"));
    } finally {
      Files.deleteIfExists(overrideFile);
      helmChartFile.delete();
    }
  }

  @Test
  public void testHelmInstallWithEmptyCommonLabels() throws IOException {
    // Create a temporary override file with empty commonLabels
    Path overrideFile = Files.createTempFile("test-overrides", ".yml");
    String yamlContent = "commonLabels: {}\n" + "replicas: 3\n";
    Files.write(overrideFile, yamlContent.getBytes());

    // Create a dummy helm chart file for versions < 2.8.0.0
    File helmChartFile = new File(TMP_CHART_PATH, "yugabyte-2.7-helm-legacy.tar.gz");
    helmChartFile.getParentFile().mkdirs();
    helmChartFile.createNewFile();

    try {
      setupKubernetesManagerForHelmTests();
      // Mock helm list to return empty (no existing release)
      ShellResponse listResponse = ShellResponse.create(0, "");
      // Mock helm install response
      ShellResponse installResponse = ShellResponse.create(0, "Release installed");
      // Mock the 5-parameter run method that execCommand uses
      when(shellProcessHandler.run(
              anyList(),
              anyMap(),
              anyBoolean(),
              anyString(),
              any(RedactingService.RedactionTarget.class)))
          .thenReturn(listResponse)
          .thenReturn(installResponse);

      // Mock getHelmPackagePath
      when(mockAppConfig.getString("yb.helm.packagePath")).thenReturn(TMP_CHART_PATH);
      when(mockConfGetter.getConfForScope(any(Universe.class), any())).thenReturn(300L);

      kubernetesManager.helmInstall(
          universe.getUniverseUUID(),
          "2.7.0.0-b1", // Use version < 2.8.0.0 to use legacy chart
          configProvider,
          defaultProvider.getUuid(),
          "demo-universe",
          "demo-namespace",
          overrideFile.toString());

      // Verify helm install was called without --labels flag when commonLabels is empty
      // Note: execCommand uses the 5-parameter run method
      ArgumentCaptor<List<String>> commandCaptor = ArgumentCaptor.forClass(List.class);
      Mockito.verify(shellProcessHandler, times(3))
          .run(
              commandCaptor.capture(),
              anyMap(),
              anyBoolean(),
              anyString(),
              any(RedactingService.RedactionTarget.class));
      List<List<String>> allCommands = commandCaptor.getAllValues();
      List<String> installCommand = allCommands.get(2);
      assertTrue(
          "helm install command should not contain --labels flag when commonLabels is empty",
          !installCommand.contains("--labels"));
    } finally {
      Files.deleteIfExists(overrideFile);
      helmChartFile.delete();
    }
  }

  // ---------------------------------------------------------------------------
  // helmInstall retry safety (PLAT-22307)
  //
  // A retried EditKubernetesUniverse re-runs HELM_INSTALL for AZs whose release the previous
  // attempt already created. Uninstalling a healthy release there deletes pods that may be
  // serving quorum masters, so only a release helm cannot converge on its own is recreated.
  // ---------------------------------------------------------------------------

  /**
   * Stubs the shell handler that helmInstall/helmUpgrade go through, recording each command.
   *
   * @param helmListOutput what 'helm list --short' returns
   * @param helmStatusJson what 'helm status -o json' returns, or null to fail the call the way helm
   *     does for a release that does not exist
   * @return the commands issued, in order
   */
  private List<List<String>> stubHelmShellCommands(String helmListOutput, String helmStatusJson) {
    List<List<String>> issued = new ArrayList<>();
    AtomicBoolean uninstalled = new AtomicBoolean(false);
    when(shellProcessHandler.run(
            anyList(),
            anyMap(),
            anyBoolean(),
            anyString(),
            any(RedactingService.RedactionTarget.class)))
        .thenAnswer(
            invocation -> {
              List<String> cmd = invocation.getArgument(0);
              issued.add(cmd);
              if (cmd.contains("status")) {
                return helmStatusJson == null
                    ? ShellResponse.create(1, "Error: release: not found")
                    : ShellResponse.create(0, helmStatusJson);
              }
              if (cmd.contains("list")) {
                // A successful uninstall removes the release, so stop listing it afterwards.
                return ShellResponse.create(0, uninstalled.get() ? "" : helmListOutput);
              }
              if (cmd.contains("uninstall")) {
                uninstalled.set(true);
              }
              return ShellResponse.create(0, "ok");
            });
    return issued;
  }

  /** True if any issued command starts with the given words. */
  private static boolean issuedCommand(List<List<String>> commands, String... prefix) {
    List<String> expected = ImmutableList.copyOf(prefix);
    return commands.stream()
        .anyMatch(
            cmd ->
                cmd.size() >= expected.size() && cmd.subList(0, expected.size()).equals(expected));
  }

  /** Sets up the chart, config and file mocks helmInstall/helmUpgrade need. */
  private File setUpHelmInstallTest() throws IOException {
    File helmChartFile = new File(TMP_CHART_PATH, "yugabyte-2.7-helm-legacy.tar.gz");
    helmChartFile.getParentFile().mkdirs();
    helmChartFile.createNewFile();
    setupKubernetesManagerForHelmTests();
    when(mockAppConfig.getString("yb.helm.packagePath")).thenReturn(TMP_CHART_PATH);
    when(mockConfGetter.getConfForScope(any(Universe.class), any())).thenReturn(300L);
    // helmUpgrade renders a template to disk before diffing.
    when(fileHelperService.createTempFile("helm-template", ".output"))
        .thenReturn(Files.createTempFile("helm-template", ".output"));
    return helmChartFile;
  }

  private void runHelmInstall(Path overrideFile) {
    kubernetesManager.helmInstall(
        universe.getUniverseUUID(),
        "2.7.0.0-b1", // version < 2.8.0.0 uses the legacy chart
        configProvider,
        defaultProvider.getUuid(),
        "demo-universe",
        "demo-namespace",
        overrideFile.toString());
  }

  /** The issued command that starts with the given words. */
  private static List<String> commandStartingWith(List<List<String>> commands, String... prefix) {
    List<String> expected = ImmutableList.copyOf(prefix);
    return commands.stream()
        .filter(
            cmd ->
                cmd.size() >= expected.size() && cmd.subList(0, expected.size()).equals(expected))
        .findFirst()
        .orElseThrow(() -> new AssertionError("no command starting with " + expected));
  }

  private void runHelmInstall(Path overrideFile, boolean waitForReady) {
    kubernetesManager.helmInstall(
        universe.getUniverseUUID(),
        "2.7.0.0-b1",
        configProvider,
        defaultProvider.getUuid(),
        "demo-universe",
        "demo-namespace",
        overrideFile.toString(),
        null /* postRendererPath */,
        waitForReady);
  }

  // The create-time install of a universe with the tserver readiness probe must not wait for Ready:
  // the probe can't pass before YBA writes the placement, which comes after the install.
  @Test
  public void testHelmInstallWaitsForReadyOnlyWhenAsked() throws IOException {
    Path overrideFile = Files.createTempFile("test-overrides", ".yml");
    Files.write(overrideFile, "replicas: 3\n".getBytes());
    File helmChartFile = setUpHelmInstallTest();
    try {
      List<List<String>> commands = stubHelmShellCommands("", null /* helm status fails */);
      runHelmInstall(overrideFile, false /* waitForReady */);
      List<String> noWait = commandStartingWith(commands, "helm", "install", "demo-universe");
      assertTrue(noWait.toString(), noWait.contains("--timeout"));
      assertFalse(noWait.toString(), noWait.contains("--wait"));

      commands.clear();
      runHelmInstall(overrideFile);
      List<String> withWait = commandStartingWith(commands, "helm", "install", "demo-universe");
      assertTrue(withWait.toString(), withWait.contains("--wait"));
    } finally {
      Files.deleteIfExists(overrideFile);
      helmChartFile.delete();
    }
  }

  // A retried install that finds the release deployed converges it with helm upgrade, which must
  // skip the Ready wait too, or the retry would hang the same way.
  @Test
  public void testHelmInstallConvergeUpgradeKeepsNoWait() throws IOException {
    Path overrideFile = Files.createTempFile("test-overrides", ".yml");
    Files.write(overrideFile, "replicas: 3\n".getBytes());
    File helmChartFile = setUpHelmInstallTest();
    try {
      List<List<String>> commands =
          stubHelmShellCommands(
              "demo-universe\n", "{\"info\": {\"status\": \"deployed\"}, \"version\": 1}");
      runHelmInstall(overrideFile, false /* waitForReady */);
      List<String> upgrade = commandStartingWith(commands, "helm", "upgrade", "demo-universe");
      assertTrue(upgrade.toString(), upgrade.contains("--timeout"));
      assertFalse(upgrade.toString(), upgrade.contains("--wait"));
    } finally {
      Files.deleteIfExists(overrideFile);
      helmChartFile.delete();
    }
  }

  @Test
  public void testHelmUpgradeWaitsForReadyOnlyWhenAsked() throws IOException {
    Path overrideFile = Files.createTempFile("test-overrides", ".yml");
    Files.write(overrideFile, "replicas: 3\n".getBytes());
    File helmChartFile = setUpHelmInstallTest();
    try {
      List<List<String>> commands = stubHelmShellCommands("", null);
      kubernetesManager.helmUpgrade(
          universe.getUniverseUUID(),
          "2.7.0.0-b1",
          configProvider,
          "demo-universe",
          "demo-namespace",
          overrideFile.toString(),
          null /* postRendererPath */,
          false /* waitForReady */);
      List<String> noWait = commandStartingWith(commands, "helm", "upgrade", "demo-universe");
      assertTrue(noWait.toString(), noWait.contains("--timeout"));
      assertFalse(noWait.toString(), noWait.contains("--wait"));

      commands.clear();
      kubernetesManager.helmUpgrade(
          universe.getUniverseUUID(),
          "2.7.0.0-b1",
          configProvider,
          "demo-universe",
          "demo-namespace",
          overrideFile.toString());
      List<String> withWait = commandStartingWith(commands, "helm", "upgrade", "demo-universe");
      assertTrue(withWait.toString(), withWait.contains("--wait"));
    } finally {
      Files.deleteIfExists(overrideFile);
      helmChartFile.delete();
    }
  }

  @Test
  public void testHelmInstallUpgradesInPlaceWhenReleaseAlreadyDeployed() throws IOException {
    Path overrideFile = Files.createTempFile("test-overrides", ".yml");
    Files.write(overrideFile, "replicas: 3\n".getBytes());
    File helmChartFile = setUpHelmInstallTest();
    try {
      List<List<String>> commands =
          stubHelmShellCommands(
              "demo-universe\n", "{\"info\": {\"status\": \"deployed\"}, \"version\": 1}");

      runHelmInstall(overrideFile);

      assertFalse(
          "a deployed release must never be uninstalled -- its pods may be quorum masters",
          issuedCommand(commands, "helm", "uninstall"));
      assertFalse(
          "a deployed release must not be reinstalled", issuedCommand(commands, "helm", "install"));
      assertTrue(
          "expected the release to be converged with helm upgrade",
          issuedCommand(commands, "helm", "upgrade", "demo-universe"));
    } finally {
      Files.deleteIfExists(overrideFile);
      helmChartFile.delete();
    }
  }

  @Test
  @Parameters({"failed", "pending-install", "pending-upgrade", "unknown"})
  public void testHelmInstallRecreatesReleaseNotInDeployedState(String status) throws IOException {
    Path overrideFile = Files.createTempFile("test-overrides", ".yml");
    Files.write(overrideFile, "replicas: 3\n".getBytes());
    File helmChartFile = setUpHelmInstallTest();
    try {
      List<List<String>> commands =
          stubHelmShellCommands(
              "demo-universe\n",
              String.format("{\"info\": {\"status\": \"%s\"}, \"version\": 1}", status));

      runHelmInstall(overrideFile);

      // Helm cannot converge these states, so recreating the release is still the right recovery.
      assertTrue(
          "expected helm uninstall for a release in state " + status,
          issuedCommand(commands, "helm", "uninstall", "demo-universe"));
      assertTrue(
          "expected helm install for a release in state " + status,
          issuedCommand(commands, "helm", "install", "demo-universe"));
    } finally {
      Files.deleteIfExists(overrideFile);
      helmChartFile.delete();
    }
  }

  @Test
  public void testHelmInstallInstallsWhenReleaseDoesNotExist() throws IOException {
    Path overrideFile = Files.createTempFile("test-overrides", ".yml");
    Files.write(overrideFile, "replicas: 3\n".getBytes());
    File helmChartFile = setUpHelmInstallTest();
    try {
      List<List<String>> commands = stubHelmShellCommands("", null /* helm status fails */);

      runHelmInstall(overrideFile);

      assertFalse("nothing to uninstall", issuedCommand(commands, "helm", "uninstall"));
      assertTrue(
          "expected helm install", issuedCommand(commands, "helm", "install", "demo-universe"));
    } finally {
      Files.deleteIfExists(overrideFile);
      helmChartFile.delete();
    }
  }

  @Test
  public void testHelmInstallDoesNotMatchReleaseNameBySubstring() throws IOException {
    Path overrideFile = Files.createTempFile("test-overrides", ".yml");
    Files.write(overrideFile, "replicas: 3\n".getBytes());
    File helmChartFile = setUpHelmInstallTest();
    try {
      // 'helm list --short' prints one release per line. 'demo-universe-2' must not be read as
      // 'demo-universe' being present, which used to send an uninstall for a release that does
      // not exist and fail the subtask.
      List<List<String>> commands =
          stubHelmShellCommands("demo-universe-2\nsome-other-release\n", null);

      runHelmInstall(overrideFile);

      assertFalse(
          "must not uninstall on a substring match", issuedCommand(commands, "helm", "uninstall"));
      assertTrue(
          "expected helm install", issuedCommand(commands, "helm", "install", "demo-universe"));
    } finally {
      Files.deleteIfExists(overrideFile);
      helmChartFile.delete();
    }
  }

  @Test
  public void testHelmReleaseExistsMatchesWholeLinesOnly() {
    setupKubernetesManagerForHelmTests();
    stubHelmShellCommands("demo-universe-2\ndemo-universe\nunrelated\n", null);

    assertTrue(kubernetesManager.helmReleaseExists(configProvider, "demo-universe", "demo-ns"));
    assertTrue(kubernetesManager.helmReleaseExists(configProvider, "demo-universe-2", "demo-ns"));
    assertFalse(kubernetesManager.helmReleaseExists(configProvider, "demo-univ", "demo-ns"));
    assertFalse(kubernetesManager.helmReleaseExists(configProvider, "demo-universe-3", "demo-ns"));
  }

  @Test
  public void testGetHelmReleaseStatus() {
    setupKubernetesManagerForHelmTests();
    stubHelmShellCommands("", "{\"info\": {\"status\": \"deployed\"}, \"version\": 3}");
    assertEquals(
        Optional.of("deployed"),
        kubernetesManager.getHelmReleaseStatus(configProvider, "demo-universe", "demo-ns"));
  }

  @Test
  public void testGetHelmReleaseStatusEmptyWhenReleaseMissing() {
    setupKubernetesManagerForHelmTests();
    stubHelmShellCommands("", null /* helm status fails */);
    assertEquals(
        Optional.empty(),
        kubernetesManager.getHelmReleaseStatus(configProvider, "demo-universe", "demo-ns"));
  }

  @Test
  public void testGetHelmReleaseStatusEmptyOnUnparseableOutput() {
    setupKubernetesManagerForHelmTests();
    stubHelmShellCommands("", "not json");
    assertEquals(
        Optional.empty(),
        kubernetesManager.getHelmReleaseStatus(configProvider, "demo-universe", "demo-ns"));
  }

  private List<List<String>> runDeleteStorage(
      List<String> helmReleaseNames, int stsExitCode, int pvcExitCode) {
    setupKubernetesManagerForHelmTests();
    when(mockConfGetter.getConfForScope(any(Universe.class), any())).thenReturn(900L);
    when(shellProcessHandler.run(anyList(), any(ShellProcessContext.class)))
        .thenReturn(ShellResponse.create(stsExitCode, "No resources found"))
        .thenReturn(ShellResponse.create(pvcExitCode, "No resources found"));
    try {
      kubernetesManager.deleteStorage(
          universe.getUniverseUUID(), configProvider, helmReleaseNames, "demo-namespace");
    } finally {
      Mockito.verify(shellProcessHandler, Mockito.atLeastOnce())
          .run(command.capture(), context.capture());
    }
    return command.getAllValues();
  }

  @Test
  public void testDeleteStorageDeletesStatefulSetsThenPVCs() {
    List<List<String>> commands = runDeleteStorage(ImmutableList.of("demo-az1"), 0, 0);
    assertEquals(
        ImmutableList.of(
            ImmutableList.of(
                "kubectl",
                "delete",
                "statefulset",
                "--namespace",
                "demo-namespace",
                "-l",
                "release in (demo-az1)",
                "--ignore-not-found",
                "--timeout",
                "900s"),
            ImmutableList.of(
                "kubectl",
                "delete",
                "pvc",
                "--namespace",
                "demo-namespace",
                "-l",
                "release in (demo-az1)",
                "--timeout",
                "900s")),
        commands);
  }

  private List<List<String>> runDeleteNamespaceIfUnused(ShellResponse inUse, int deleteExitCode) {
    setupKubernetesManagerForHelmTests();
    when(mockConfGetter.getConfForScope(any(Universe.class), any())).thenReturn(900L);
    when(shellProcessHandler.run(anyList(), any(ShellProcessContext.class)))
        .thenReturn(inUse)
        .thenReturn(ShellResponse.create(deleteExitCode, ""));
    try {
      kubernetesManager.deleteNamespaceIfUnused(
          universe.getUniverseUUID(), configProvider, "demo-namespace");
    } finally {
      Mockito.verify(shellProcessHandler, Mockito.atLeastOnce())
          .run(command.capture(), context.capture());
    }
    return command.getAllValues();
  }

  private static final List<String> NAMESPACE_USERS_COMMAND =
      ImmutableList.of(
          "kubectl", "get", "statefulsets,pvc,secrets", "-n", "demo-namespace", "-o", "name");

  @Test
  public void testDeleteNamespaceIfUnusedDeletesUnusedNamespace() {
    assertEquals(
        ImmutableList.of(
            NAMESPACE_USERS_COMMAND,
            ImmutableList.of(
                "kubectl",
                "delete",
                "namespace",
                "demo-namespace",
                "--ignore-not-found",
                "--timeout",
                "900s")),
        // The pull secret goes with the namespace.
        runDeleteNamespaceIfUnused(ShellResponse.create(0, "secret/pull-secret\n"), 0));
  }

  @Test
  public void testDeleteNamespaceIfUnusedKeepsNamespaceInUse() {
    assertEquals(
        ImmutableList.of(NAMESPACE_USERS_COMMAND),
        runDeleteNamespaceIfUnused(
            ShellResponse.create(0, "persistentvolumeclaim/datadir0-yb-tserver-0\n"), 0));
  }

  @Test
  public void testDeleteNamespaceIfUnusedKeepsNamespaceOfStartedHelmInstall() {
    assertEquals(
        ImmutableList.of(NAMESPACE_USERS_COMMAND),
        runDeleteNamespaceIfUnused(
            ShellResponse.create(
                0, "secret/pull-secret\nsecret/sh.helm.release.v1.yb-demo-az1.v1\n"),
            0));
  }

  @Test
  public void testDeleteNamespaceIfUnusedKeepsNamespaceItCannotCheck() {
    assertThrows(
        RuntimeException.class,
        () -> runDeleteNamespaceIfUnused(ShellResponse.create(1, "connection refused"), 0));
    assertEquals(ImmutableList.of(NAMESPACE_USERS_COMMAND), command.getAllValues());
  }

  @Test
  public void testDeleteStorageForSeveralReleases() {
    List<List<String>> commands = runDeleteStorage(ImmutableList.of("demo-az1", "demo-az2"), 0, 0);
    assertEquals(2, commands.size());
    assertEquals("release in (demo-az1,demo-az2)", commands.get(0).get(6));
    assertEquals("release in (demo-az1,demo-az2)", commands.get(1).get(6));
  }

  @Test
  public void testDeleteStorageFailsWhenStatefulSetDeleteFails() {
    RuntimeException e =
        assertThrows(
            RuntimeException.class, () -> runDeleteStorage(ImmutableList.of("demo-az1"), 1, 0));
    assertTrue(e.getMessage(), e.getMessage().startsWith("Unable to delete StatefulSets"));
    Mockito.verify(shellProcessHandler, times(1)).run(anyList(), any(ShellProcessContext.class));
  }

  @Test
  public void testDeleteStorageFailsWhenPVCDeleteFails() {
    RuntimeException e =
        assertThrows(
            RuntimeException.class, () -> runDeleteStorage(ImmutableList.of("demo-az1"), 0, 1));
    assertTrue(e.getMessage(), e.getMessage().startsWith("Unable to delete PVCs"));
  }
}
