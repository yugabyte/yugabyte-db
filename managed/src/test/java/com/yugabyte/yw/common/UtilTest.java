// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.common;

import static org.hamcrest.MatcherAssert.assertThat;
import static org.hamcrest.Matchers.hasItem;
import static org.hamcrest.Matchers.lessThanOrEqualTo;
import static org.hamcrest.Matchers.not;
import static org.junit.Assert.assertEquals;
import static org.junit.Assert.assertFalse;
import static org.junit.Assert.assertNotEquals;
import static org.junit.Assert.assertNull;
import static org.junit.Assert.assertThrows;
import static org.junit.Assert.assertTrue;
import static org.mockito.ArgumentMatchers.any;
import static org.mockito.Mockito.doReturn;
import static org.mockito.Mockito.mock;
import static org.mockito.Mockito.when;
import static play.mvc.Http.Status.BAD_REQUEST;

import com.cronutils.utils.StringUtils;
import com.fasterxml.jackson.databind.JsonNode;
import com.google.common.collect.ImmutableMap;
import com.yugabyte.yw.cloud.PublicCloudConstants.Architecture;
import com.yugabyte.yw.commissioner.Common.CloudType;
import com.yugabyte.yw.common.config.GlobalConfKeys;
import com.yugabyte.yw.common.config.ProviderConfKeys;
import com.yugabyte.yw.common.config.RuntimeConfGetter;
import com.yugabyte.yw.common.password.PasswordPolicyService;
import com.yugabyte.yw.common.utils.FileUtils;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams.Cluster;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams.ClusterType;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams.UserIntent;
import com.yugabyte.yw.models.AttachDetachSpec;
import com.yugabyte.yw.models.Customer;
import com.yugabyte.yw.models.Provider;
import com.yugabyte.yw.models.ProviderDetails;
import com.yugabyte.yw.models.Universe;
import com.yugabyte.yw.models.Users;
import com.yugabyte.yw.models.helpers.CloudSpecificInfo;
import com.yugabyte.yw.models.helpers.NodeDetails;
import com.yugabyte.yw.models.helpers.NodeDetails.NodeState;
import com.yugabyte.yw.models.helpers.provider.OnPremCloudInfo;
import java.io.File;
import java.nio.file.Files;
import java.nio.file.Path;
import java.nio.file.Paths;
import java.text.SimpleDateFormat;
import java.time.Duration;
import java.util.Date;
import java.util.HashSet;
import java.util.List;
import java.util.Map;
import java.util.Set;
import java.util.UUID;
import java.util.concurrent.TimeUnit;
import junitparams.JUnitParamsRunner;
import junitparams.Parameters;
import junitparams.converters.Nullable;
import junitparams.naming.TestCaseName;
import org.apache.commons.lang3.RandomStringUtils;
import org.junit.Rule;
import org.junit.Test;
import org.junit.runner.RunWith;
import org.mockito.junit.MockitoJUnit;
import org.mockito.junit.MockitoRule;

@RunWith(JUnitParamsRunner.class)
public class UtilTest extends FakeDBApplication {

  @Rule public MockitoRule mockitoRule = MockitoJUnit.rule();

  @Test
  public void testGetNodePrefixWithInvalidCustomerId() {
    try {
      Util.getNodePrefix(1L, "demo");
    } catch (Exception e) {
      assertEquals("Invalid Customer Id: 1", e.getMessage());
    }
  }

  @Test
  public void randomPasswordsMeetTheDefaultPolicy() {
    Customer customer = ModelFactory.testCustomer();
    PasswordPolicyService policy = app.injector().instanceOf(PasswordPolicyService.class);
    // Decoding random bytes as UTF-8 put a disallowed ` in about 6% of passwords.
    for (int i = 0; i < 1000; i++) {
      policy.checkPasswordPolicy(customer.getUuid(), Util.getRandomPassword());
    }
  }

  @Test
  public void testGetNodePrefix() {
    Customer c = ModelFactory.testCustomer();
    String nodePrefix = Util.getNodePrefix(c.getId(), "demo");
    assertEquals("yb-tc-demo", nodePrefix);
  }

  @Test
  public void testGetKeysNotPresent() {
    Map<String, String> existing =
        ImmutableMap.of(
            "Cust", "Test",
            "Dept", "HR",
            "Remove", "This",
            "This", "Also");
    Map<String, String> newMap =
        ImmutableMap.of(
            "Cust", "Test",
            "Dept", "NewHR");
    assertEquals(Util.getKeysNotPresent(existing, newMap), "This,Remove");

    newMap =
        ImmutableMap.of(
            "Cust", "Test",
            "Dept", "NewHR",
            "Remove", "ABCD",
            "This", "BCDF",
            "Just", "Coz");
    assertEquals(Util.getKeysNotPresent(existing, newMap), "");

    assertEquals(existing.size(), 4);
    assertEquals(newMap.size(), 5);
  }

  private static NodeDetails createNode(UUID uuid, boolean isMaster, NodeState state) {
    NodeDetails node = new NodeDetails();
    node.azUuid = uuid;
    node.isMaster = isMaster;
    node.state = state;
    return node;
  }

  @Test
  @Parameters(method = "parametersToTestNeedMasterQuorumRestore")
  @TestCaseName("{method} TC({0}) Zones count {0} nodes per zones {1}")
  public void testNeedMasterQuorumRestore(
      String tcName,
      int azCount,
      int[] countsInAZ,
      int[] mastersInAZ,
      int[] stoppedInAZ,
      int mastersToBeAdded,
      boolean[] expectedResults) {

    UUID[] azUUIDs = new UUID[azCount];
    for (int i = 0; i < azCount; i++) {
      azUUIDs[i] = UUID.randomUUID();
    }
    Cluster cluster = new Cluster(ClusterType.PRIMARY, new UserIntent());
    Set<NodeDetails> nodeDetailsSet =
        prepareNodes(cluster, azUUIDs, azCount, countsInAZ, mastersInAZ, stoppedInAZ);

    // Going through all the zones trying to add a node
    NodeDetails currentNode = createNode(null, false, NodeState.Stopped);
    for (int i = 0; i < azCount; i++) {
      currentNode.azUuid = azUUIDs[i];
      assertEquals(
          "Zone to probe " + i,
          expectedResults[i],
          Util.needMasterQuorumRestore(currentNode, nodeDetailsSet, mastersToBeAdded));
    }
  }

  private static Set<NodeDetails> prepareNodes(
      Cluster cluster,
      UUID[] azUUIDs,
      int azCount,
      int[] countsInAZ,
      int[] mastersInAZ,
      int[] stoppedInAZ) {
    Set<NodeDetails> nodeDetailsSet = new HashSet<>();
    for (int i = 0; i < azCount; i++) {
      int mastersToPlace = mastersInAZ[i];
      int stoppedCount = stoppedInAZ[i];
      for (int j = 0; j < countsInAZ[i]; j++) {
        boolean isStopped = (mastersToPlace <= 0) && (stoppedCount > 0);
        if (isStopped) {
          stoppedCount--;
        }
        NodeDetails node =
            createNode(
                azUUIDs[i], mastersToPlace > 0, isStopped ? NodeState.Stopped : NodeState.Live);
        node.placementUuid = cluster.uuid;
        nodeDetailsSet.add(node);
        mastersToPlace--;
      }
    }
    return nodeDetailsSet;
  }

  @SuppressWarnings("unused")
  private Object[] parametersToTestNeedMasterQuorumRestore() {
    return new Object[][] {
      // One zone without masters, one master to place
      {"A", 1, $(1), $(0), $(1), 1, $(true)},
      // Three zones, one stopped node in each zone
      // TODO: placement into z2 should not be allowed because masters should
      // be placed evenly; this will be fixed later
      {"B", 3, $(2, 3, 2), $(1, 2, 1), $(1, 1, 1), 1, $(true, true, true)},
      // Three zones, no masters in z1; should not allow to place master in z2 and z3
      {"C", 3, $(1, 1, 1), $(0, 1, 1), $(1, 0, 0), 1, $(true, false, false)},
    };
  }

  @Test
  @Parameters(method = "parametersToTestAreMastersUnderReplicated")
  @TestCaseName("{method} TC({0}) Zones count {1} RF {2} nodes per zones {3}")
  public void testAreMastersUnderReplicated(
      String tcName,
      int azCount,
      int replicationFactor,
      int[] countsInAZ,
      int[] mastersInAZ,
      int[] stoppedInAZ,
      boolean[] expectedResults) {

    UUID[] azUUIDs = new UUID[azCount];
    for (int i = 0; i < azCount; i++) {
      azUUIDs[i] = UUID.randomUUID();
    }

    UniverseDefinitionTaskParams taskParams = new UniverseDefinitionTaskParams();
    Cluster cluster = new Cluster(ClusterType.PRIMARY, new UserIntent());
    cluster.uuid = UUID.randomUUID();
    cluster.userIntent.replicationFactor = replicationFactor;
    taskParams.clusters.add(cluster);
    taskParams.nodeDetailsSet =
        prepareNodes(cluster, azUUIDs, azCount, countsInAZ, mastersInAZ, stoppedInAZ);

    Universe universe = mock(Universe.class);
    doReturn(taskParams.nodeDetailsSet).when(universe).getNodes();
    doReturn(taskParams).when(universe).getUniverseDetails();
    doReturn(cluster).when(universe).getCluster(cluster.uuid);

    // Going through all the zones trying to add a node
    NodeDetails currentNode = createNode(null, false, NodeState.Stopped);
    currentNode.placementUuid = cluster.uuid;
    for (int i = 0; i < azCount; i++) {
      currentNode.azUuid = azUUIDs[i];
      assertEquals(
          "Zone to probe " + i,
          expectedResults[i],
          Util.areMastersUnderReplicated(currentNode, universe));
    }
  }

  @SuppressWarnings("unused")
  private Object[] parametersToTestAreMastersUnderReplicated() {
    return new Object[][] {
      // AZ=1, RF=1, no running masters, test node in zone 0 => true
      {"A", 1, 1, $(1), $(0), $(1), $(true)},
      // AZ=1, RF=1, one master is running, test node in zone 0 => false
      {"B", 1, 1, $(1), $(1), $(1), $(false)},

      // AZ=3, RF=3, one stopped node in each zone, one master in each zone
      {"C", 3, 3, $(2, 2, 2), $(1, 1, 1), $(1, 1, 1), $(false, false, false)},
      // AZ=3, RF=3, one stopped node in each zone, no masters in z2
      {"D", 3, 3, $(2, 1, 2), $(1, 0, 1), $(1, 1, 1), $(false, true, false)},
      // AZ=3, RF=3, no masters in z1; should not allow to place master in z2 and z3
      {"E", 3, 3, $(1, 1, 1), $(0, 1, 1), $(1, 0, 0), $(true, false, false)},
      // AZ=3, RF=3, one stopped node in each zone, no masters at all
      {"F", 3, 3, $(1, 1, 1), $(0, 0, 0), $(1, 1, 1), $(true, true, true)},

      // AZ=3, RF=5, one stopped node in each zone
      // TODO: placement into second zone should not be allowed because masters should
      // be placed evenly; this will be fixed later
      {"G", 3, 5, $(2, 3, 2), $(1, 2, 1), $(1, 1, 1), $(true, true, true)},
      // AZ=3, RF=5, one stopped node in each zone, all masters are already placed
      {"H", 3, 5, $(2, 2, 2), $(2, 2, 1), $(1, 1, 1), $(false, false, false)},
      // AZ=3, RF=5, the same scenario, no stopped nodes
      {"I", 3, 5, $(2, 2, 2), $(2, 2, 1), $(0, 0, 0), $(false, false, false)},
    };
  }

  @SafeVarargs
  public static int[] $(int... values) {
    return values;
  }

  @SafeVarargs
  public static boolean[] $(boolean... values) {
    return values;
  }

  @Test
  public void testAreMastersUnderReplicatedForReadReplicaNode() {
    int azCount = 3;
    UUID[] azUUIDs = new UUID[azCount];
    for (int i = 0; i < azCount; i++) {
      azUUIDs[i] = UUID.randomUUID();
    }

    UniverseDefinitionTaskParams taskParams = new UniverseDefinitionTaskParams();
    Cluster cluster = new Cluster(ClusterType.PRIMARY, new UserIntent());
    cluster.uuid = UUID.randomUUID();
    cluster.userIntent.replicationFactor = 3;
    taskParams.clusters.add(cluster);
    taskParams.nodeDetailsSet =
        prepareNodes(cluster, azUUIDs, azCount, $(3, 3, 3), $(0, 0, 0), $(1, 1, 1));

    Cluster replicaCluster = new Cluster(ClusterType.ASYNC, new UserIntent());
    replicaCluster.uuid = UUID.randomUUID();
    taskParams.clusters.add(replicaCluster);

    Universe universe = mock(Universe.class);
    doReturn(taskParams.nodeDetailsSet).when(universe).getNodes();
    doReturn(taskParams).when(universe).getUniverseDetails();
    doReturn(cluster).when(universe).getCluster(cluster.uuid);
    doReturn(replicaCluster).when(universe).getCluster(replicaCluster.uuid);

    NodeDetails currentNode = createNode(null, false, NodeState.Stopped);
    currentNode.placementUuid = replicaCluster.uuid;
    taskParams.nodeDetailsSet.add(currentNode);

    assertFalse(Util.areMastersUnderReplicated(currentNode, universe));
  }

  @Test
  // @formatter:off
  @Parameters({
    "filename, filename", // no path
    ",", // empty name
    "null, null", // null values
    "/test, test",
    "/part1/part2/filename, filename",
    "/part1/part2/,"
  })
  // @formatter:on
  public void testGetFileName(@Nullable String fullName, @Nullable String fileName) {
    assertEquals(fileName, FileUtils.getFileName(fullName));
  }

  // TODO: Add tests for other functions

  @Test
  public void testCompareYbVersions() {
    assertEquals(0, Util.compareYbVersions("2.5.2.0", "2.5.2.0"));
    assertEquals(0, Util.compareYbVersions("2.5.2.0-b5", "2.5.2.0-b5"));

    assertTrue(Util.compareYbVersions("2.5.2.1", "2.5.2.0") > 0);
    assertTrue(Util.compareYbVersions("3.5.2.0", "2.5.2.0") > 0);
    assertTrue(Util.compareYbVersions("2.5.2.1-b10", "2.5.2.0-b5") > 0);
    assertTrue(Util.compareYbVersions("2.5.2.0-b10", "2.5.2.0-b5") > 0);

    assertTrue(Util.compareYbVersions("2.5.2.0", "2.5.2.1") < 0);
    assertTrue(Util.compareYbVersions("2.5.2.0", "3.5.2.0") < 0);
    assertTrue(Util.compareYbVersions("2.5.2.0-b5", "2.5.2.1-b10") < 0);
    assertTrue(Util.compareYbVersions("2.5.2.0-b5", "2.5.2.0-b10") < 0);

    assertEquals(0, Util.compareYbVersions("2.5.2.0-b5", "2.5.2.0-custom"));
    assertEquals(0, Util.compareYbVersions("2.5.2.0-custom1", "2.5.2.0-custom2"));

    Exception exception =
        assertThrows(RuntimeException.class, () -> Util.compareYbVersions("2.2-b5", "2.6.50"));
    assertEquals("Unable to parse YB version strings", exception.getMessage());
  }

  @Test
  public void testRemoveEnclosingDoubleQuotes() {
    // Removes, happy path.
    assertEquals("baz", Util.removeEnclosingDoubleQuotes("\"baz\""));
    // Doesn't remove single internal quotes
    assertEquals("ba\"z", Util.removeEnclosingDoubleQuotes("\"ba\"z\""));
    // Doesn't remove pair of internal quotes.
    assertEquals("a\"ba\"z", Util.removeEnclosingDoubleQuotes("a\"ba\"z"));
    // Doesn't remove only starting quotes.
    assertEquals("\"baz", Util.removeEnclosingDoubleQuotes("\"baz"));
    // Doesn't remove only ending quotes.
    assertEquals("baz\"", Util.removeEnclosingDoubleQuotes("baz\""));
    // Empty string
    assertEquals("", Util.removeEnclosingDoubleQuotes(""));
    // Null string
    assertNull(Util.removeEnclosingDoubleQuotes(null));
  }

  @Test
  public void testDeleteDirectory() {
    File folder = new File("certificates");
    folder.mkdir();
    new File("certificates/ca.cert");
    new File("certificates/cb.cert");
    FileUtils.deleteDirectory(folder);
    assertFalse(folder.exists());
  }

  @Test
  @Parameters({
    "yyyy-MM-dd HH:mm:ss",
    "yyyy-MM-dd'T'HH:mm:ss",
    "EEE MMM dd HH:mm:ss zzz yyyy",
    "yyyyMMddhhmm"
  })
  public void testGetUnixTimeFromString(String timeStampFormat) {
    try {
      Date date = new Date();
      SimpleDateFormat dateFormat = new SimpleDateFormat(timeStampFormat);
      String currDate = dateFormat.format(date);
      long currentTimeUnix = Util.microUnixTimeFromDateString(currDate, timeStampFormat);
      String recievedDate = dateFormat.format(new Date(currentTimeUnix / 1000L));
      assertEquals(currDate, recievedDate);
    } catch (Exception e) {
      assertNull(e);
    }
  }

  @Test
  public void testHashStringNoConflict() {
    Set<String> hashes = new HashSet<>();
    for (int i = 0; i < 50; i++) {
      String name = "MyTestUniverse-" + i;
      String hash = Util.hashString(name);
      assertThat(hashes, not(hasItem(hash)));
      hashes.add(hash);
      hash = Util.hashString(name.toLowerCase());
      assertThat(hashes, not(hasItem(hash)));
      hashes.add(hash);
    }
  }

  @Test
  @Parameters({
    "MyTestUniverse1, mytestuniverse1-07f44fae",
    "mytestuniverse1, mytestuniverse1",
    "MyTestUniverseMyTestUniverseMyTestUniverseMyTestUniverseMyTestUniverse1,"
        + "mytestuniversemytestuniversemytestuniversemytestuniver-6d67fa22"
  })
  public void testSanitizeKubernetesNamespace(String univName, String expectedNamespace) {
    String namespace = Util.sanitizeKubernetesNamespace(univName, 0);
    assertEquals(expectedNamespace, namespace);
    assertThat("Max namespace length", namespace.length(), lessThanOrEqualTo(63));
  }

  @Parameters({
    "CREATE USER FOO PASSWORD REDACTED; CREATE USER BAR PASSWORD REDACTED;,"
        + "CREATE USER FOO PASSWORD 'fooBar'; CREATE USER BAR PASSWORD 'fooBar';",
    "\"ALTER USER \"yugabyte\" WITH PASSWORD REDACTED; "
        + "SELECT pg_stat_statements_reset();\"',"
        + "\"ALTER USER \"yugabyte\" WITH PASSWORD '\"'\"'FO@BAR'\"'\"'; "
        + "SELECT pg_stat_statements_reset();\"'"
  })
  @Test
  public void testYsqlRedaction(String output, String input) {
    assertEquals(output, Util.redactYsqlQuery(input));
  }

  @Test
  public void testYsqlRedactionOfUnterminatedQuotedAndLowercasePasswords() {
    assertEquals(
        "CREATE USER u PASSWORD REDACTED", Util.redactYsqlQuery("CREATE USER u PASSWORD 'p@ss'"));
    assertEquals(
        "ALTER USER u PASSWORD REDACTED; SELECT 1;",
        Util.redactYsqlQuery("ALTER USER u PASSWORD 'a'';b'; SELECT 1;"));
    assertEquals(
        "create user u PASSWORD REDACTED", Util.redactYsqlQuery("create user u password 'x y'"));
    // The shape NodeUniverseManager logs: the query inside ysqlsh -c "...", $ escaped for bash.
    assertEquals(
        "ysqlsh -d 'yugabyte' -c \"CREATE USER s PASSWORD REDACTED\"",
        Util.redactYsqlQuery("ysqlsh -d 'yugabyte' -c \"CREATE USER s PASSWORD 'Up1\\$ ''q'\""));
    // Older '"'"'-escaped form with a quote inside the password.
    assertEquals(
        "ALTER USER u PASSWORD REDACTED; SELECT 1;",
        Util.redactYsqlQuery("ALTER USER u PASSWORD '\"'\"'a'\"'\"''\"'\"'b'\"'\"'; SELECT 1;"));
  }

  @Test
  public void testYsqlRedactionOfDoubledQuotedPasswords() {
    // ManageCatalogUpgradeSuperUser writes the password inside a format() string.
    assertEquals(
        "EXECUTE format('CREATE ROLE r WITH LOGIN PASSWORD REDACTED VALID UNTIL ''%s'';', time);",
        Util.redactYsqlQuery(
            "EXECUTE format('CREATE ROLE r WITH LOGIN PASSWORD ''Ab1!@^*zQ9'' VALID UNTIL"
                + " ''%s'';', time);"));
    assertEquals(
        "EXECUTE format('ALTER ROLE r PASSWORD REDACTED');",
        Util.redactYsqlQuery("EXECUTE format('ALTER ROLE r PASSWORD ''Ab1!@^*zQ9''');"));
    // A plain password that starts with two quotes is not a doubled literal.
    assertEquals(
        "ALTER USER u WITH PASSWORD REDACTED; SELECT 1;",
        Util.redactYsqlQuery("ALTER USER u WITH PASSWORD '''''Secret1'; SELECT 1;"));
  }

  @Test
  @Parameters({
    "3ns, 3",
    "2us, 2000",
    "5\u00b5s, 5000",
    "1ms, 1000000",
    "5s, 5000000000",
    "1m, 60000000000",
    "2h, 7200000000000",
    "1d, 86400000000000",
    "1h2m3s, 3723000000000",
    "1ms2us3ns, 1002003"
  })
  public void testGoDurationConversion(String goDuration, long expectedNanos) {
    Duration duration = Util.goDurationToJava(goDuration);
    long nanos = TimeUnit.SECONDS.toNanos(duration.getSeconds()) + duration.getNano();
    assertEquals(expectedNanos, nanos);
  }

  @Test
  @Parameters({
    "kg10, abc",
    "eij0, abcd",
    "n000, 1",
    "tdxk, ReallyReallyLongStringStillHashIs4CharactersOnly"
  })
  public void testBase36hash(String output, String input) {
    assertEquals(output, Util.base36hash(input));
  }

  @Test
  public void testGetFileSize() {
    int maxCharsBatch = 8192; // ~ 8 KB
    int minChars = 1;
    StringBuilder data = new StringBuilder(StringUtils.EMPTY);
    for (int i = 0; i < 100; i++) {
      data.append(RandomStringUtils.randomAlphabetic(minChars, maxCharsBatch));
    }
    Path tmpFilePath = Paths.get(TestHelper.createTempFile(data.toString()));

    long actualFileSize = data.toString().getBytes().length;
    long fileSize = FileUtils.getFileSize(tmpFilePath.toString());

    org.apache.commons.io.FileUtils.deleteQuietly(new File(tmpFilePath.toString()));

    assertTrue(fileSize == actualFileSize);
    assertTrue(Files.notExists(tmpFilePath));
  }

  @Test
  public void testMaybeGetEmailFromContext() {
    Customer defaultCustomer = ModelFactory.testCustomer();
    Users defaultUser = ModelFactory.testUser(defaultCustomer);
    // Case 1: Happy path
    TestUtils.setFakeHttpContext(defaultUser, "sg@yftt.com");
    String userEmail = Util.maybeGetEmailFromContext();
    assertEquals(userEmail, "sg@yftt.com");
    // Case 2: getUser is null
    TestUtils.setFakeHttpContext(null, "ok@g.com");
    userEmail = Util.maybeGetEmailFromContext();
    assertEquals(userEmail, "Unknown");
    // Case 3: getEmail is null
    TestUtils.setFakeHttpContext(defaultUser, null);
    userEmail = Util.maybeGetEmailFromContext();
    assertEquals(userEmail, "Unknown");
    // Case 4: empty
    TestUtils.setFakeHttpContext(defaultUser, "");
    userEmail = Util.maybeGetEmailFromContext();
    assertEquals(userEmail, "");
  }

  @Test
  public void testAddJsonPathToLeafNodes() {
    // Account for all JSON types, boolean, int, double, null, string.
    JsonNode input =
        Util.convertStringToJson(
            "{\"sin\": true,"
                + "\"obj\": {\"c\": \"two\", \"d\": 3},"
                + "\"oArr\": [4.1, {\"f\": null}],"
                + "\"arr\": [9, 10, \"\"]}");
    JsonNode output = Util.addJsonPathToLeafNodes(input);
    assertEquals(
        Util.convertStringToJson(
            "{\"sin\":{\"jsonPath\":\"$.sin\",\"value\":true},"
                + " \"obj\":{\"c\":{\"jsonPath\":\"$.obj.c\",\"value\":\"two\"},"
                + " \"d\":{\"jsonPath\":\"$.obj.d\",\"value\":3}},"
                + " \"oArr\":[{\"jsonPath\":\"$.oArr[0]\",\"value\":4.1},"
                + " {\"f\":{\"jsonPath\":\"$.oArr[1].f\",\"value\":null}}],"
                + " \"arr\":[{\"jsonPath\":\"$.arr[0]\",\"value\":9},"
                + " {\"jsonPath\":\"$.arr[1]\",\"value\":10},"
                + "{\"jsonPath\":\"$.arr[2]\",\"value\":\"\"}]}"),
        output);
    assertNotEquals(input, output);

    // Array with single element
    assertEquals(
        Util.convertStringToJson("[{\"jsonPath\": \"$[0]\", \"value\": \"yb\"}]"),
        Util.addJsonPathToLeafNodes(Util.convertStringToJson("[\"yb\"]")));

    // Empty containers like array and object remain as it is
    JsonNode emptyContainers = Util.convertStringToJson("{\"no\": {}, \"na\": []}");
    assertEquals(emptyContainers, Util.addJsonPathToLeafNodes(emptyContainers));
  }

  @Test
  public void testIsUniverseOwner_MatchingUUIDs() {
    Universe universe = mock(Universe.class);
    ConfigHelper configHelper = mock(ConfigHelper.class);
    YsqlQueryExecutor ysqlQueryExecutor = mock(YsqlQueryExecutor.class);
    RuntimeConfGetter confGetter = mock(RuntimeConfGetter.class);

    UUID currentYwUuid = UUID.randomUUID();
    UUID storedYwUuid = currentYwUuid; // Same UUID

    when(configHelper.getYugawareUUID()).thenReturn(currentYwUuid);

    YsqlQueryExecutor.ConsistencyInfoResp consistencyInfo =
        mock(YsqlQueryExecutor.ConsistencyInfoResp.class);
    when(consistencyInfo.getYwUUID()).thenReturn(storedYwUuid);
    when(ysqlQueryExecutor.getConsistencyInfo(any(Universe.class))).thenReturn(consistencyInfo);

    assertTrue(
        "Should return true when UUIDs match",
        Util.isUniverseOwner(universe, configHelper, ysqlQueryExecutor, confGetter));
  }

  @Test
  public void testIsUniverseOwner_DifferentUUIDs() {
    Universe universe = mock(Universe.class);
    ConfigHelper configHelper = mock(ConfigHelper.class);
    YsqlQueryExecutor ysqlQueryExecutor = mock(YsqlQueryExecutor.class);
    RuntimeConfGetter confGetter = mock(RuntimeConfGetter.class);

    UUID currentYwUuid = UUID.randomUUID();
    UUID storedYwUuid = UUID.randomUUID(); // Different UUID

    when(configHelper.getYugawareUUID()).thenReturn(currentYwUuid);

    YsqlQueryExecutor.ConsistencyInfoResp consistencyInfo =
        mock(YsqlQueryExecutor.ConsistencyInfoResp.class);
    when(consistencyInfo.getYwUUID()).thenReturn(storedYwUuid);
    when(ysqlQueryExecutor.getConsistencyInfo(any(Universe.class))).thenReturn(consistencyInfo);

    assertFalse(
        "Should return false when UUIDs don't match",
        Util.isUniverseOwner(universe, configHelper, ysqlQueryExecutor, confGetter));
  }

  @Test
  public void testIsUniverseOwner_NullCurrentYwUuid() {
    Universe universe = mock(Universe.class);
    ConfigHelper configHelper = mock(ConfigHelper.class);
    YsqlQueryExecutor ysqlQueryExecutor = mock(YsqlQueryExecutor.class);
    RuntimeConfGetter confGetter = mock(RuntimeConfGetter.class);

    when(configHelper.getYugawareUUID()).thenReturn(null);

    PlatformServiceException exception =
        assertThrows(
            "Should throw exception when current YW UUID is null",
            PlatformServiceException.class,
            () -> Util.isUniverseOwner(universe, configHelper, ysqlQueryExecutor, confGetter));

    assertTrue(
        "Exception should mention UUID not found",
        exception.getMessage().contains("Current YugabyteDB Anywhere UUID not found"));
  }

  @Test
  public void testIsUniverseOwner_NullStoredYwUuid() {
    Universe universe = mock(Universe.class);
    ConfigHelper configHelper = mock(ConfigHelper.class);
    YsqlQueryExecutor ysqlQueryExecutor = mock(YsqlQueryExecutor.class);
    RuntimeConfGetter confGetter = mock(RuntimeConfGetter.class);

    UUID currentYwUuid = UUID.randomUUID();
    when(configHelper.getYugawareUUID()).thenReturn(currentYwUuid);
    when(universe.getName()).thenReturn("test-universe");

    YsqlQueryExecutor.ConsistencyInfoResp consistencyInfo =
        mock(YsqlQueryExecutor.ConsistencyInfoResp.class);
    when(consistencyInfo.getYwUUID()).thenReturn(null);
    when(ysqlQueryExecutor.getConsistencyInfo(any(Universe.class))).thenReturn(consistencyInfo);

    // When stored UUID is null (YCQL-only universe), assume owned and return true
    assertTrue(
        "Should return true when stored YW UUID is null (YCQL-only universe, skip validation)",
        Util.isUniverseOwner(universe, configHelper, ysqlQueryExecutor, confGetter));
  }

  @Test
  public void testGetStoredYwUuid_ValidResponse() {
    Universe universe = mock(Universe.class);
    YsqlQueryExecutor ysqlQueryExecutor = mock(YsqlQueryExecutor.class);
    RuntimeConfGetter confGetter = mock(RuntimeConfGetter.class);

    UUID expectedUuid = UUID.randomUUID();
    YsqlQueryExecutor.ConsistencyInfoResp consistencyInfo =
        mock(YsqlQueryExecutor.ConsistencyInfoResp.class);
    when(consistencyInfo.getYwUUID()).thenReturn(expectedUuid);
    when(ysqlQueryExecutor.getConsistencyInfo(any(Universe.class))).thenReturn(consistencyInfo);

    UUID result = Util.getStoredYwUuid(universe, ysqlQueryExecutor, confGetter);

    assertEquals("Should return the UUID from consistency info", expectedUuid, result);
  }

  @Test
  public void testGetStoredYwUuid_NullConsistencyInfo() {
    Universe universe = mock(Universe.class);
    YsqlQueryExecutor ysqlQueryExecutor = mock(YsqlQueryExecutor.class);
    RuntimeConfGetter confGetter = mock(RuntimeConfGetter.class);

    when(universe.getName()).thenReturn("test-universe");
    when(ysqlQueryExecutor.getConsistencyInfo(any(Universe.class))).thenReturn(null);

    // When consistency info is null (e.g., YCQL-only universe), should return null gracefully
    UUID result = Util.getStoredYwUuid(universe, ysqlQueryExecutor, confGetter);
    assertNull("Should return null when consistency info is null (YCQL-only universe)", result);
  }

  @Test
  public void testGetStoredYwUuid_ExceptionThrown() {
    Universe universe = mock(Universe.class);
    YsqlQueryExecutor ysqlQueryExecutor = mock(YsqlQueryExecutor.class);
    RuntimeConfGetter confGetter = mock(RuntimeConfGetter.class);

    when(universe.getName()).thenReturn("test-universe");
    when(ysqlQueryExecutor.getConsistencyInfo(any(Universe.class)))
        .thenThrow(new RuntimeException("Database error"));

    PlatformServiceException exception =
        assertThrows(
            "Should throw PlatformServiceException when query fails",
            PlatformServiceException.class,
            () -> Util.getStoredYwUuid(universe, ysqlQueryExecutor, confGetter));

    assertTrue(
        "Exception should mention error querying YW UUID",
        exception.getMessage().contains("Error querying YW UUID"));
  }

  @Test
  public void testvalidateUniverseOwnershipAndNotDetached_DetachedUniverse() {
    Universe universe = mock(Universe.class);
    ConfigHelper configHelper = mock(ConfigHelper.class);
    YsqlQueryExecutor ysqlQueryExecutor = mock(YsqlQueryExecutor.class);
    RuntimeConfGetter confGetter = mock(RuntimeConfGetter.class);

    // Mock attach/detach feature enabled
    when(confGetter.getGlobalConf(GlobalConfKeys.attachDetachEnabled)).thenReturn(true);

    UniverseDefinitionTaskParams taskParams = new UniverseDefinitionTaskParams();
    taskParams.universeDetached = true;

    // Set up primary cluster with valid version to ensure validation runs
    UniverseDefinitionTaskParams.UserIntent userIntent =
        new UniverseDefinitionTaskParams.UserIntent();
    userIntent.ybSoftwareVersion = "2024.2.0.0-b1"; // Valid version for attach/detach
    taskParams.upsertPrimaryCluster(userIntent, null, null);

    when(universe.getUniverseDetails()).thenReturn(taskParams);
    when(universe.getName()).thenReturn("test-universe");

    PlatformServiceException exception =
        assertThrows(
            "Should throw exception for detached universe",
            PlatformServiceException.class,
            () ->
                Util.validateUniverseOwnershipAndNotDetached(
                    universe, configHelper, ysqlQueryExecutor, confGetter));

    assertTrue(
        "Exception should mention detached universe",
        exception.getMessage().contains("is detached"));
  }

  @Test
  public void testvalidateUniverseOwnershipAndNotDetached_NotOwner() {
    Universe universe = mock(Universe.class);
    ConfigHelper configHelper = mock(ConfigHelper.class);
    YsqlQueryExecutor ysqlQueryExecutor = mock(YsqlQueryExecutor.class);
    RuntimeConfGetter confGetter = mock(RuntimeConfGetter.class);

    // Mock attach/detach feature enabled
    when(confGetter.getGlobalConf(GlobalConfKeys.attachDetachEnabled)).thenReturn(true);

    UniverseDefinitionTaskParams taskParams = new UniverseDefinitionTaskParams();
    taskParams.universeDetached = false;

    // Set up primary cluster with valid version to ensure validation runs
    UniverseDefinitionTaskParams.UserIntent userIntent =
        new UniverseDefinitionTaskParams.UserIntent();
    userIntent.ybSoftwareVersion = "2024.2.0.0-b1"; // Valid version for attach/detach
    taskParams.upsertPrimaryCluster(userIntent, null, null);

    when(universe.getUniverseDetails()).thenReturn(taskParams);
    when(universe.getName()).thenReturn("test-universe");

    UUID currentYwUuid = UUID.randomUUID();
    UUID storedYwUuid = UUID.randomUUID(); // Different UUID

    when(configHelper.getYugawareUUID()).thenReturn(currentYwUuid);

    YsqlQueryExecutor.ConsistencyInfoResp consistencyInfo =
        mock(YsqlQueryExecutor.ConsistencyInfoResp.class);
    when(consistencyInfo.getYwUUID()).thenReturn(storedYwUuid);
    when(ysqlQueryExecutor.getConsistencyInfo(any(Universe.class))).thenReturn(consistencyInfo);

    PlatformServiceException exception =
        assertThrows(
            "Should throw exception when not owner",
            PlatformServiceException.class,
            () ->
                Util.validateUniverseOwnershipAndNotDetached(
                    universe, configHelper, ysqlQueryExecutor, confGetter));

    assertTrue(
        "Exception should mention different YBA instance",
        exception.getMessage().contains("belongs to different YugabyteDB Anywhere instance"));
  }

  @Test
  public void testvalidateUniverseOwnershipAndNotDetached_ValidOwner() {
    Universe universe = mock(Universe.class);
    ConfigHelper configHelper = mock(ConfigHelper.class);
    YsqlQueryExecutor ysqlQueryExecutor = mock(YsqlQueryExecutor.class);
    RuntimeConfGetter confGetter = mock(RuntimeConfGetter.class);

    // Mock attach/detach feature enabled
    when(confGetter.getGlobalConf(GlobalConfKeys.attachDetachEnabled)).thenReturn(true);

    UniverseDefinitionTaskParams taskParams = new UniverseDefinitionTaskParams();
    taskParams.universeDetached = false;

    // Set up primary cluster with valid version to ensure validation runs
    UniverseDefinitionTaskParams.UserIntent userIntent =
        new UniverseDefinitionTaskParams.UserIntent();
    userIntent.ybSoftwareVersion = "2024.2.0.0-b1"; // Valid version for attach/detach
    taskParams.upsertPrimaryCluster(userIntent, null, null);

    when(universe.getUniverseDetails()).thenReturn(taskParams);
    when(universe.getName()).thenReturn("test-universe");

    UUID currentYwUuid = UUID.randomUUID();
    UUID storedYwUuid = currentYwUuid; // Same UUID

    when(configHelper.getYugawareUUID()).thenReturn(currentYwUuid);

    YsqlQueryExecutor.ConsistencyInfoResp consistencyInfo =
        mock(YsqlQueryExecutor.ConsistencyInfoResp.class);
    when(consistencyInfo.getYwUUID()).thenReturn(storedYwUuid);
    when(ysqlQueryExecutor.getConsistencyInfo(any(Universe.class))).thenReturn(consistencyInfo);

    // Should not throw any exception
    Util.validateUniverseOwnershipAndNotDetached(
        universe, configHelper, ysqlQueryExecutor, confGetter);
  }

  @Test
  public void testIsUniverseOwner_DetachedUniverseUuid() {
    Universe universe = mock(Universe.class);
    ConfigHelper configHelper = mock(ConfigHelper.class);
    YsqlQueryExecutor ysqlQueryExecutor = mock(YsqlQueryExecutor.class);
    RuntimeConfGetter confGetter = mock(RuntimeConfGetter.class);

    UUID currentYwUuid = UUID.randomUUID();
    when(configHelper.getYugawareUUID()).thenReturn(currentYwUuid);
    when(universe.getName()).thenReturn("test-universe");

    // Stored UUID is DETACHED_UNIVERSE_UUID (orphaned universe)
    YsqlQueryExecutor.ConsistencyInfoResp consistencyInfo =
        mock(YsqlQueryExecutor.ConsistencyInfoResp.class);
    when(consistencyInfo.getYwUUID()).thenReturn(AttachDetachSpec.DETACHED_UNIVERSE_UUID);
    when(ysqlQueryExecutor.getConsistencyInfo(any(Universe.class))).thenReturn(consistencyInfo);

    PlatformServiceException exception =
        assertThrows(
            "Should throw exception for orphaned universe (DETACHED_UNIVERSE_UUID)",
            PlatformServiceException.class,
            () -> Util.isUniverseOwner(universe, configHelper, ysqlQueryExecutor, confGetter));

    assertTrue(
        "Exception should mention orphaned universe",
        exception.getMessage().contains("has no owner")
            && exception.getMessage().contains("orphaned"));
  }

  @Test
  public void testvalidateUniverseOwnershipAndNotDetached_OldDbVersion() {
    Universe universe = mock(Universe.class);
    ConfigHelper configHelper = mock(ConfigHelper.class);
    YsqlQueryExecutor ysqlQueryExecutor = mock(YsqlQueryExecutor.class);
    RuntimeConfGetter confGetter = mock(RuntimeConfGetter.class);

    // Mock attach/detach feature enabled
    when(confGetter.getGlobalConf(GlobalConfKeys.attachDetachEnabled)).thenReturn(true);

    UniverseDefinitionTaskParams taskParams = new UniverseDefinitionTaskParams();
    taskParams.universeDetached = false;

    // Set up universe with old DB version (before attach/detach support)
    UniverseDefinitionTaskParams.UserIntent userIntent =
        new UniverseDefinitionTaskParams.UserIntent();
    userIntent.ybSoftwareVersion = "2.18.0.0-b1"; // Old version
    taskParams.upsertPrimaryCluster(userIntent, null, null);

    when(universe.getUniverseDetails()).thenReturn(taskParams);
    when(universe.getName()).thenReturn("test-universe");

    // Should not throw - validation should be skipped for old versions
    Util.validateUniverseOwnershipAndNotDetached(
        universe, configHelper, ysqlQueryExecutor, confGetter);
  }

  @Test
  public void testvalidateUniverseOwnershipAndNotDetached_NullDbVersion() {
    Universe universe = mock(Universe.class);
    ConfigHelper configHelper = mock(ConfigHelper.class);
    YsqlQueryExecutor ysqlQueryExecutor = mock(YsqlQueryExecutor.class);
    RuntimeConfGetter confGetter = mock(RuntimeConfGetter.class);

    // Mock attach/detach feature enabled
    when(confGetter.getGlobalConf(GlobalConfKeys.attachDetachEnabled)).thenReturn(true);

    UniverseDefinitionTaskParams taskParams = new UniverseDefinitionTaskParams();
    taskParams.universeDetached = false;

    // Set up universe with null DB version
    UniverseDefinitionTaskParams.UserIntent userIntent =
        new UniverseDefinitionTaskParams.UserIntent();
    userIntent.ybSoftwareVersion = null; // Null version
    taskParams.upsertPrimaryCluster(userIntent, null, null);

    when(universe.getUniverseDetails()).thenReturn(taskParams);
    when(universe.getName()).thenReturn("test-universe");

    // Should not throw - validation should be skipped for null versions
    Util.validateUniverseOwnershipAndNotDetached(
        universe, configHelper, ysqlQueryExecutor, confGetter);
  }

  @Test
  public void testvalidateUniverseOwnershipAndNotDetached_YcqlOnlyUniverse() {
    Universe universe = mock(Universe.class);
    ConfigHelper configHelper = mock(ConfigHelper.class);
    YsqlQueryExecutor ysqlQueryExecutor = mock(YsqlQueryExecutor.class);
    RuntimeConfGetter confGetter = mock(RuntimeConfGetter.class);

    // Mock attach/detach feature enabled
    when(confGetter.getGlobalConf(GlobalConfKeys.attachDetachEnabled)).thenReturn(true);

    UniverseDefinitionTaskParams taskParams = new UniverseDefinitionTaskParams();
    taskParams.universeDetached = false;

    // Set up YCQL-only universe (YSQL disabled)
    UniverseDefinitionTaskParams.UserIntent userIntent =
        new UniverseDefinitionTaskParams.UserIntent();
    userIntent.ybSoftwareVersion = "2024.2.0.0-b1"; // Valid version
    userIntent.enableYSQL = false; // YCQL-only
    taskParams.upsertPrimaryCluster(userIntent, null, null);

    when(universe.getUniverseDetails()).thenReturn(taskParams);
    when(universe.getName()).thenReturn("test-universe");

    // Mock configHelper to return a valid UUID (needed if validation progresses to isUniverseOwner)
    when(configHelper.getYugawareUUID()).thenReturn(UUID.randomUUID());

    // Should not throw - validation should be skipped for YCQL-only universes
    Util.validateUniverseOwnershipAndNotDetached(
        universe, configHelper, ysqlQueryExecutor, confGetter);
  }

  @Test
  public void testvalidateUniverseOwnershipAndNotDetached_FeatureDisabled() {
    Universe universe = mock(Universe.class);
    ConfigHelper configHelper = mock(ConfigHelper.class);
    YsqlQueryExecutor ysqlQueryExecutor = mock(YsqlQueryExecutor.class);
    RuntimeConfGetter confGetter = mock(RuntimeConfGetter.class);

    // Mock attach/detach feature DISABLED
    when(confGetter.getGlobalConf(GlobalConfKeys.attachDetachEnabled)).thenReturn(false);

    UniverseDefinitionTaskParams taskParams = new UniverseDefinitionTaskParams();
    taskParams.universeDetached = true;

    // Set up universe with valid version
    UniverseDefinitionTaskParams.UserIntent userIntent =
        new UniverseDefinitionTaskParams.UserIntent();
    userIntent.ybSoftwareVersion = "2024.2.0.0-b1";
    taskParams.upsertPrimaryCluster(userIntent, null, null);

    when(universe.getUniverseDetails()).thenReturn(taskParams);
    when(universe.getName()).thenReturn("test-universe");

    // validation should be skipped entirely when feature is disabled
    Util.validateUniverseOwnershipAndNotDetached(
        universe, configHelper, ysqlQueryExecutor, confGetter);
  }

  private static Provider buildProvider(CloudType cloudType, boolean enableMultiTenancy) {
    Provider provider = mock(Provider.class);
    ProviderDetails details = new ProviderDetails();
    ProviderDetails.CloudInfo cloudInfo = new ProviderDetails.CloudInfo();
    if (cloudType == CloudType.onprem) {
      OnPremCloudInfo onpremInfo = new OnPremCloudInfo();
      onpremInfo.enableMultiTenancy = enableMultiTenancy;
      cloudInfo.onprem = onpremInfo;
    }
    details.setCloudInfo(cloudInfo);
    when(provider.getDetails()).thenReturn(details);
    when(provider.getCloudCode()).thenReturn(cloudType);
    return provider;
  }

  private static UserIntent buildUserIntent(CloudType cloudType, boolean cpuCgroupConfigured) {
    UserIntent userIntent = new UserIntent();
    userIntent.providerType = cloudType;
    userIntent.setCpuCgroupConfigured(cpuCgroupConfigured);
    return userIntent;
  }

  @Test
  public void testConfigureCgroup_alreadyConfigured_returnsTrue() {
    // If the cluster is already marked as cgroup-configured, the method should
    // short-circuit to true regardless of provider type or runtime config.
    RuntimeConfGetter confGetter = mock(RuntimeConfGetter.class);
    UserIntent userIntent = buildUserIntent(CloudType.aws, true);
    Provider provider = buildProvider(CloudType.aws, false);

    assertTrue(Util.configureCgroup(userIntent, provider, true, confGetter));
    assertTrue(Util.configureCgroup(userIntent, provider, false, confGetter));
  }

  @Test
  public void testConfigureCgroup_onpremWithMultiTenancyEnabled_returnsTrue() {
    // On-prem providers with multi-tenancy enabled at the provider level should
    // always get cgroup configured, regardless of the runtime flag.
    RuntimeConfGetter confGetter = mock(RuntimeConfGetter.class);
    UserIntent userIntent = buildUserIntent(CloudType.onprem, false);
    Provider provider = buildProvider(CloudType.onprem, true);

    assertTrue(Util.configureCgroup(userIntent, provider, true, confGetter));
    assertTrue(Util.configureCgroup(userIntent, provider, false, confGetter));
  }

  @Test
  public void testConfigureCgroup_onpremWithoutMultiTenancy_provisionFlagTrue_returnsFalse() {
    // On-prem without multi-tenancy falls through to the runtime flag check when
    // provisioning; if the provider scope flag is enabled, cgroup is configured.
    RuntimeConfGetter confGetter = mock(RuntimeConfGetter.class);
    UserIntent userIntent = buildUserIntent(CloudType.onprem, false);
    Provider provider = buildProvider(CloudType.onprem, false);
    when(confGetter.getConfForScope(provider, ProviderConfKeys.enableCgroupConfiguration))
        .thenReturn(true);

    assertFalse(Util.configureCgroup(userIntent, provider, true, confGetter));
  }

  @Test
  public void testConfigureCgroup_onpremWithoutMultiTenancy_provisionFlagFalse_returnsFalse() {
    RuntimeConfGetter confGetter = mock(RuntimeConfGetter.class);
    UserIntent userIntent = buildUserIntent(CloudType.onprem, false);
    Provider provider = buildProvider(CloudType.onprem, false);
    when(confGetter.getConfForScope(provider, ProviderConfKeys.enableCgroupConfiguration))
        .thenReturn(false);

    assertFalse(Util.configureCgroup(userIntent, provider, true, confGetter));
  }

  @Test
  public void testConfigureCgroup_onpremNotForProvision_returnsFalse() {
    // Outside the provisioning path the runtime flag is not consulted; the result
    // defaults to false unless the universe is already cgroup-configured or the
    // on-prem provider has multi-tenancy enabled.
    RuntimeConfGetter confGetter = mock(RuntimeConfGetter.class);
    UserIntent userIntent = buildUserIntent(CloudType.onprem, false);
    Provider provider = buildProvider(CloudType.onprem, false);

    assertFalse(Util.configureCgroup(userIntent, provider, false, confGetter));
  }

  @Test
  public void testConfigureCgroup_kubernetes_alwaysFalse() {
    // Kubernetes providers never use the cgroup configuration path.
    RuntimeConfGetter confGetter = mock(RuntimeConfGetter.class);
    UserIntent userIntent = buildUserIntent(CloudType.kubernetes, false);
    Provider provider = buildProvider(CloudType.kubernetes, false);
    when(confGetter.getConfForScope(provider, ProviderConfKeys.enableCgroupConfiguration))
        .thenReturn(true);

    assertFalse(Util.configureCgroup(userIntent, provider, true, confGetter));
    assertFalse(Util.configureCgroup(userIntent, provider, false, confGetter));
  }

  @Test
  public void testConfigureCgroup_aws_provisionFlagTrue_returnsTrue() {
    // For public cloud providers during provisioning, the runtime flag controls
    // whether cgroup is configured.
    RuntimeConfGetter confGetter = mock(RuntimeConfGetter.class);
    UserIntent userIntent = buildUserIntent(CloudType.aws, false);
    Provider provider = buildProvider(CloudType.aws, false);
    when(confGetter.getConfForScope(provider, ProviderConfKeys.enableCgroupConfiguration))
        .thenReturn(true);

    assertTrue(Util.configureCgroup(userIntent, provider, true, confGetter));
  }

  @Test
  public void testConfigureCgroup_aws_provisionFlagFalse_returnsFalse() {
    RuntimeConfGetter confGetter = mock(RuntimeConfGetter.class);
    UserIntent userIntent = buildUserIntent(CloudType.aws, false);
    Provider provider = buildProvider(CloudType.aws, false);
    when(confGetter.getConfForScope(provider, ProviderConfKeys.enableCgroupConfiguration))
        .thenReturn(false);

    assertFalse(Util.configureCgroup(userIntent, provider, true, confGetter));
  }

  @Test
  public void testConfigureCgroup_aws_notForProvision_returnsFalse() {
    // Outside provisioning (e.g. ConfigureServer subtask path without override)
    // the runtime flag is not consulted for public clouds either.
    RuntimeConfGetter confGetter = mock(RuntimeConfGetter.class);
    UserIntent userIntent = buildUserIntent(CloudType.aws, false);
    Provider provider = buildProvider(CloudType.aws, false);

    assertFalse(Util.configureCgroup(userIntent, provider, false, confGetter));
  }

  @Test
  public void testConfigureCgroup_gcp_provisionFlagTrue_returnsTrue() {
    RuntimeConfGetter confGetter = mock(RuntimeConfGetter.class);
    UserIntent userIntent = buildUserIntent(CloudType.gcp, false);
    Provider provider = buildProvider(CloudType.gcp, false);
    when(confGetter.getConfForScope(provider, ProviderConfKeys.enableCgroupConfiguration))
        .thenReturn(true);

    assertTrue(Util.configureCgroup(userIntent, provider, true, confGetter));
  }

  @Test
  public void testGetPostgresCompatiblePassword() {
    Set<String> passwords = new HashSet<>();
    for (int i = 0; i < 500; i++) {
      String password = Util.getPostgresCompatiblePassword();
      assertEquals(Util.POSTGRES_PASSWORD_LENGTH, password.length());
      assertFalse("contains '$$': " + password, password.contains("$$"));
      assertFalse("contains '$': " + password, password.contains("$"));
      for (char c : password.toCharArray()) {
        assertTrue(
            "unexpected char '" + c + "' in " + password,
            Util.POSTGRES_PASSWORD_ALLOWED_CHARS.indexOf(c) >= 0);
      }
      passwords.add(password);
    }
    assertEquals(500, passwords.size());
  }

  @Test
  public void testTaskParamsUpdater_sameArchAcrossProviders_succeeds() {
    UniverseDefinitionTaskParams taskParams = new UniverseDefinitionTaskParams();
    Util.TaskParamsUpdater updater = new Util.TaskParamsUpdater(taskParams);
    Provider first = providerWithUuid(UUID.randomUUID());
    Provider second = providerWithUuid(UUID.randomUUID());

    updater.setArch(first, Architecture.x86_64);
    updater.setArch(second, Architecture.x86_64);

    assertEquals(Architecture.x86_64, taskParams.arch);
  }

  @Test
  public void testTaskParamsUpdater_differentArchAcrossProviders_fails() {
    UniverseDefinitionTaskParams taskParams = new UniverseDefinitionTaskParams();
    Util.TaskParamsUpdater updater = new Util.TaskParamsUpdater(taskParams);
    UUID firstUuid = UUID.randomUUID();
    UUID secondUuid = UUID.randomUUID();
    Provider first = providerWithUuid(firstUuid);
    Provider second = providerWithUuid(secondUuid);

    updater.setArch(first, Architecture.x86_64);
    PlatformServiceException exception =
        assertThrows(
            PlatformServiceException.class, () -> updater.setArch(second, Architecture.aarch64));

    assertEquals(BAD_REQUEST, exception.getHttpStatus());
    assertTrue(exception.getMessage().contains("Architecture"));
    assertTrue(exception.getMessage().contains(firstUuid + " has x86_64"));
    assertTrue(exception.getMessage().contains(secondUuid + " has aarch64"));
  }

  private static Provider providerWithUuid(UUID uuid) {
    Provider provider = mock(Provider.class);
    when(provider.getUuid()).thenReturn(uuid);
    return provider;
  }

  private static NodeDetails nodeWithIps(String privateIp, String secondaryPrivateIp) {
    NodeDetails node = new NodeDetails();
    node.cloudInfo = new CloudSpecificInfo();
    node.cloudInfo.private_ip = privateIp;
    node.cloudInfo.secondary_private_ip = secondaryPrivateIp;
    return node;
  }

  @Test
  public void testGetSecondaryToPrivateIps() {
    NodeDetails noCloudInfo = new NodeDetails();
    Map<String, String> ips =
        Util.getSecondaryToPrivateIps(
            List.of(
                nodeWithIps("10.0.0.1", "192.168.0.1"),
                nodeWithIps("10.0.0.2", "192.168.0.2"),
                nodeWithIps("10.0.0.3", null),
                nodeWithIps("10.0.0.4", "null"),
                nodeWithIps("10.0.0.5", "10.0.0.5"),
                nodeWithIps(null, "192.168.0.6"),
                nodeWithIps("null", "192.168.0.7"),
                nodeWithIps("10.0.0.8", ""),
                noCloudInfo));
    assertEquals(Map.of("192.168.0.1", "10.0.0.1", "192.168.0.2", "10.0.0.2"), ips);
  }

  @Test
  public void testGetUUIDRepresentation() {
    assertEquals(
        UUID.fromString("87d2d647-3b36-45f7-ba56-d9e3f7dae239"),
        Util.getUUIDRepresentation("87d2d6473b3645f7ba56d9e3f7dae239"));
    assertEquals(
        UUID.fromString("87d2d647-3b36-45f7-ba56-d9e3f7dae239"),
        Util.getUUIDRepresentation("87D2D6473B3645F7BA56D9E3F7DAE239"));
    assertNull(Util.getUUIDRepresentation("87d2d6473b3645f7ba56d9e3f7dae23"));
    assertNull(Util.getUUIDRepresentation("87d2d647-3b36-45f7-ba56-d9e3f7dae239"));
    assertThrows(
        IllegalArgumentException.class,
        () -> Util.getUUIDRepresentation("87d2d6473b3645f7ba56d9e3f7daezzz"));
  }
}
