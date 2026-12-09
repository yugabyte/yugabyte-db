// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.common.supportbundle;

import static com.yugabyte.yw.common.TestHelper.createTarGzipFiles;
import static com.yugabyte.yw.common.TestHelper.createTempFile;
import static org.junit.Assert.assertEquals;
import static org.junit.Assert.assertTrue;
import static org.mockito.ArgumentMatchers.any;
import static org.mockito.ArgumentMatchers.eq;
import static org.mockito.Mockito.any;
import static org.mockito.Mockito.doCallRealMethod;
import static org.mockito.Mockito.times;
import static org.mockito.Mockito.verify;
import static org.mockito.Mockito.when;

import com.typesafe.config.Config;
import com.yugabyte.yw.commissioner.tasks.params.SupportBundleTaskParams;
import com.yugabyte.yw.common.FakeDBApplication;
import com.yugabyte.yw.common.ModelFactory;
import com.yugabyte.yw.common.NodeUniverseManager;
import com.yugabyte.yw.common.SupportBundleUtil;
import com.yugabyte.yw.common.config.RuntimeConfGetter;
import com.yugabyte.yw.common.config.UniverseConfKeys;
import com.yugabyte.yw.controllers.handlers.UniverseInfoHandler;
import com.yugabyte.yw.forms.SupportBundleFormData;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams;
import com.yugabyte.yw.models.Customer;
import com.yugabyte.yw.models.SupportBundle;
import com.yugabyte.yw.models.Universe;
import com.yugabyte.yw.models.helpers.CloudSpecificInfo;
import com.yugabyte.yw.models.helpers.NodeDetails;
import java.io.File;
import java.io.FileInputStream;
import java.io.FileOutputStream;
import java.io.IOException;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.nio.file.Path;
import java.nio.file.Paths;
import java.text.SimpleDateFormat;
import java.util.Arrays;
import java.util.Date;
import java.util.HashMap;
import java.util.HashSet;
import java.util.List;
import java.util.Map;
import java.util.zip.GZIPInputStream;
import java.util.zip.GZIPOutputStream;
import org.apache.commons.io.FileUtils;
import org.apache.commons.io.IOUtils;
import org.junit.After;
import org.junit.Before;
import org.junit.Test;
import org.junit.runner.RunWith;
import org.mockito.Mock;
import org.mockito.junit.MockitoJUnitRunner;

@RunWith(MockitoJUnitRunner.class)
public class UniverseLogsComponentTest extends FakeDBApplication {
  @Mock public UniverseInfoHandler mockUniverseInfoHandler;
  @Mock public NodeUniverseManager mockNodeUniverseManager;
  @Mock public Config mockConfig;
  @Mock public SupportBundleUtil mockSupportBundleUtil = new SupportBundleUtil();
  @Mock public RuntimeConfGetter MockConfGetter;

  private final String testUniverseLogsRegexPattern =
      "((?:.*)(?:yb-)(?:master|tserver)(?:.*))(\\d{8}-\\d{6})\\.(?:.*)";
  private final String testPostgresLogsRegexPattern =
      "((?:.*)(?:postgresql)-)(\\d{4}-\\d{2}-\\d{2}_\\d{6})(?:.*)";
  private final String testConnectionPoolingLogsRegexPattern =
      "((?:.*)(?:ysql-conn-mgr)-)(\\d{4}-\\d{2}-\\d{2}_\\d{6})(?:.*)";
  private Universe universe;
  private Customer customer;
  private String fakeSupportBundleBasePath = "/tmp/yugaware_tests/support_bundle-universe_logs/";
  private String fakeSourceComponentPath = fakeSupportBundleBasePath + "yb-data/";
  private String fakeBundlePath =
      fakeSupportBundleBasePath + "yb-support-bundle-test-20220308000000.000-logs";
  private String fakeTargetComponentPath;
  private NodeDetails node = new NodeDetails();

  @Before
  public void setUp() throws Exception {
    // Setup fake temp files, universe, customer
    this.customer = ModelFactory.testCustomer();
    this.universe = ModelFactory.createUniverse(customer.getId());

    // Add a fake node to the universe with a node name
    node.nodeName = "u-n1";
    node.cloudInfo = new CloudSpecificInfo();
    node.cloudInfo.private_ip = "fake_ip";
    this.universe =
        Universe.saveDetails(
            universe.getUniverseUUID(),
            (universe) -> {
              UniverseDefinitionTaskParams universeDetails = universe.getUniverseDetails();
              universeDetails.nodeDetailsSet = new HashSet<>(Arrays.asList(node));
              universe.setUniverseDetails(universeDetails);
            });

    // Create fake temp files to "download"
    Path masterTempFile =
        Paths.get(
            createTempFile(
                fakeSourceComponentPath + "master/logs/", "tmp.txt", "test-logs-content"));
    this.fakeTargetComponentPath = fakeBundlePath + "/" + node.nodeName + "/logs";

    // List of fake logs, simulates the absolute paths of files on the node server
    List<String> fakeLogsList =
        Arrays.asList(
            "/mnt/yb-data/master/logs/yb-master.u-n1.yugabyte.log.INFO.20220127-072322.1542.gz",
            "/mnt/yb-data/master/logs/yb-master.u-n1.yugabyte.log.WARNING.20220127-045422.9107.gz");

    // Mock all the invocations with fake data
    when(mockSupportBundleUtil.getDataDirPath(any(), any(), any(), any()))
        .thenReturn(fakeSupportBundleBasePath);
    when(MockConfGetter.getConfForScope(
            any(Universe.class), eq(UniverseConfKeys.universeLogsRegexPattern)))
        .thenReturn(testUniverseLogsRegexPattern);
    when(MockConfGetter.getConfForScope(
            any(Universe.class), eq(UniverseConfKeys.postgresLogsRegexPattern)))
        .thenReturn(testPostgresLogsRegexPattern);
    when(MockConfGetter.getConfForScope(
            any(Universe.class), eq(UniverseConfKeys.connectionPoolingLogsRegexPattern)))
        .thenReturn(testConnectionPoolingLogsRegexPattern);
    when(mockSupportBundleUtil.filterFilePathsBetweenDates(
            any(), org.mockito.ArgumentMatchers.<java.util.List<String>>any(), any(), any()))
        .thenCallRealMethod();
    when(mockSupportBundleUtil.checkDateBetweenDates(any(), any(), any())).thenCallRealMethod();
    doCallRealMethod()
        .when(mockSupportBundleUtil)
        .batchWiseDownload(
            any(), any(), any(), any(), any(), any(), any(), any(), any(), eq(false));

    // Generate a fake shell response containing the entire list of file paths
    // Mocks the server response
    Map<String, Long> fakeLogPathSizeMap = new HashMap<>();
    for (String path : fakeLogsList) {
      fakeLogPathSizeMap.put(path, 10L);
    }
    when(mockNodeUniverseManager.getNodeFilePathAndSizes(any(), any(), any(), eq(1), eq("f")))
        .thenReturn(fakeLogPathSizeMap);
    // Generate a fake shell response containing the output of the "check file exists" script
    // Mocks the server response as "file existing"
    when(mockNodeUniverseManager.checkNodeIfFileExists(any(), any(), any())).thenReturn(true);

    when(mockUniverseInfoHandler.downloadNodeFile(any(), any(), any(), any(), any(), any()))
        .thenAnswer(
            answer -> {
              Path fakeTargetComponentTarGzPath =
                  Paths.get(fakeTargetComponentPath, "tempOutput.tar.gz");
              Files.createDirectories(Paths.get(fakeTargetComponentPath));
              createTarGzipFiles(Arrays.asList(masterTempFile), fakeTargetComponentTarGzPath);
              return fakeTargetComponentTarGzPath;
            });
  }

  @After
  public void tearDown() throws IOException {
    FileUtils.deleteDirectory(new File(fakeSupportBundleBasePath));
  }

  @Test
  public void testDownloadComponentBetweenDates() throws Exception {
    // Define any start and end dates to filter - doesn't matter as internally not used
    Date startDate = new Date(Long.MIN_VALUE);
    Date endDate = new Date(Long.MAX_VALUE);

    SupportBundleTaskParams params =
        new SupportBundleTaskParams(
            new SupportBundle(), new SupportBundleFormData(), customer, universe);

    // Calling the download function
    UniverseLogsComponent universeLogsComponent =
        new UniverseLogsComponent(
            mockUniverseInfoHandler,
            mockNodeUniverseManager,
            mockConfig,
            mockSupportBundleUtil,
            MockConfGetter);
    universeLogsComponent.downloadComponentBetweenDates(
        params, customer, universe, Paths.get(fakeBundlePath), startDate, endDate, node);

    // Check that the download function is called
    verify(mockUniverseInfoHandler, times(1))
        .downloadNodeFile(any(), any(), any(), any(), any(), any());

    // Check if the logs directory is created
    Boolean isDestDirCreated = new File(fakeTargetComponentPath).exists();
    assertTrue(isDestDirCreated);
  }

  @Test
  public void testGetFilesListWithSizesTimeAwareRange() throws Exception {
    SimpleDateFormat ybTs = new SimpleDateFormat("yyyyMMdd-HHmmss");
    Date startDate = ybTs.parse("20220127-073000");
    Date endDate = ybTs.parse("20220127-100000");
    String fileTypePrefix = "/mnt/yb-data/master/logs/yb-master.u-n1.yugabyte.log.INFO.";
    Map<String, Long> allLogs =
        new HashMap<>(
            Map.of(
                fileTypePrefix + "20220127-090000.1542.gz",
                10L,
                fileTypePrefix + "20220127-072322.1542.gz",
                10L,
                fileTypePrefix + "20220127-045422.1542.gz",
                10L));
    when(mockNodeUniverseManager.getNodeFilePathAndSizes(any(), any(), any(), eq(1), eq("f")))
        .thenReturn(allLogs);

    UniverseLogsComponent universeLogsComponent =
        new UniverseLogsComponent(
            mockUniverseInfoHandler,
            mockNodeUniverseManager,
            mockConfig,
            mockSupportBundleUtil,
            MockConfGetter);

    Map<String, Long> filtered =
        universeLogsComponent.getFilesListWithSizes(
            customer, null, universe, startDate, endDate, node);

    assertEquals(2, filtered.size());
    assertTrue(filtered.containsKey(fileTypePrefix + "20220127-090000.1542.gz"));
    assertTrue(filtered.containsKey(fileTypePrefix + "20220127-072322.1542.gz"));
    assertTrue(!filtered.containsKey(fileTypePrefix + "20220127-045422.1542.gz"));
  }

  @Test
  public void testGetFilesListWithSizesIncludesOnlyOnePreStartLog() throws Exception {
    SimpleDateFormat ybTs = new SimpleDateFormat("yyyyMMdd-HHmmss");
    Date startDate = ybTs.parse("20220128-000000");
    Date endDate = ybTs.parse("20220130-000000");
    String fileTypePrefix = "/mnt/yb-data/master/logs/yb-master.u-n1.yugabyte.log.INFO.";
    Map<String, Long> allLogs =
        new HashMap<>(
            Map.of(
                fileTypePrefix + "20220127-072322.1542.gz",
                10L,
                fileTypePrefix + "20220126-120000.1542.gz",
                10L,
                fileTypePrefix + "20220125-120000.1542.gz",
                10L));
    when(mockNodeUniverseManager.getNodeFilePathAndSizes(any(), any(), any(), eq(1), eq("f")))
        .thenReturn(allLogs);

    UniverseLogsComponent universeLogsComponent =
        new UniverseLogsComponent(
            mockUniverseInfoHandler,
            mockNodeUniverseManager,
            mockConfig,
            mockSupportBundleUtil,
            MockConfGetter);

    Map<String, Long> filtered =
        universeLogsComponent.getFilesListWithSizes(
            customer, null, universe, startDate, endDate, node);

    assertEquals(1, filtered.size());
    assertTrue(filtered.containsKey(fileTypePrefix + "20220127-072322.1542.gz"));
    assertTrue(!filtered.containsKey(fileTypePrefix + "20220126-120000.1542.gz"));
  }

  @Test
  public void testGetFilesListWithSizesIncludesInRangeAndOnePreStartLog() throws Exception {
    SimpleDateFormat ybTs = new SimpleDateFormat("yyyyMMdd-HHmmss");
    Date startDate = ybTs.parse("20220128-000000");
    Date endDate = ybTs.parse("20220130-000000");
    String fileTypePrefix = "/mnt/yb-data/master/logs/yb-master.u-n1.yugabyte.log.INFO.";
    Map<String, Long> allLogs =
        new HashMap<>(
            Map.of(
                fileTypePrefix + "20220129-120000.1542.gz",
                10L,
                fileTypePrefix + "20220127-072322.1542.gz",
                10L,
                fileTypePrefix + "20220126-120000.1542.gz",
                10L));
    when(mockNodeUniverseManager.getNodeFilePathAndSizes(any(), any(), any(), eq(1), eq("f")))
        .thenReturn(allLogs);

    UniverseLogsComponent universeLogsComponent =
        new UniverseLogsComponent(
            mockUniverseInfoHandler,
            mockNodeUniverseManager,
            mockConfig,
            mockSupportBundleUtil,
            MockConfGetter);

    Map<String, Long> filtered =
        universeLogsComponent.getFilesListWithSizes(
            customer, null, universe, startDate, endDate, node);

    assertEquals(2, filtered.size());
    assertTrue(filtered.containsKey(fileTypePrefix + "20220129-120000.1542.gz"));
    assertTrue(filtered.containsKey(fileTypePrefix + "20220127-072322.1542.gz"));
    assertTrue(!filtered.containsKey(fileTypePrefix + "20220126-120000.1542.gz"));
  }

  @Test
  public void testDownloadComponentBetweenDatesFiltersPgAuditAndKeepsGzipFormat() throws Exception {
    String filteredContent =
        downloadWithPgAuditFilter(
            "postgresql-2026-05-03_000000.log.gz",
            "2026-05-03 10:00:00 LOG:  statement: select 1;\n"
                + "2026-05-03 10:00:01 AUDIT:  SESSION,1,1,READ,SELECT,,,select 1;\n");
    assertTrue(filteredContent.contains("LOG:  statement: select 1;"));
    assertTrue(!filteredContent.contains("AUDIT:"));
  }

  @Test
  public void testDownloadComponentBetweenDatesFiltersPgAuditFromGzippedJsonlog() throws Exception {
    String filteredContent =
        downloadWithPgAuditFilter(
            "postgresql-2026-05-03_000000.json.gz",
            "{\"error_severity\":\"LOG\",\"message\":\"statement: select 1;\"}\n"
                + "{\"error_severity\":\"LOG\",\"message\":\"AUDIT: SESSION,1,1,READ,SELECT\"}\n");
    assertTrue(filteredContent.contains("statement: select 1;"));
    assertTrue(!filteredContent.contains("AUDIT:"));
  }

  // Runs the v1 download with pg audit filtering on a single gzipped postgres log and returns
  // the content of the filtered, still gzipped, copy.
  private String downloadWithPgAuditFilter(String fileName, String content) throws Exception {
    Date startDate = new Date(Long.MIN_VALUE);
    Date endDate = new Date(Long.MAX_VALUE);

    Path tserverLogsPath = Paths.get(fakeBundlePath, "tserver", "logs");
    Files.createDirectories(tserverLogsPath);
    File sourcePgLogGzip = tserverLogsPath.resolve(fileName).toFile();
    writeGzipString(sourcePgLogGzip, content);

    // Keep test focused on pg filtering path.
    doCallRealMethod()
        .when(mockSupportBundleUtil)
        .batchWiseDownload(
            any(), any(), any(), any(), any(), any(), any(), any(), any(), eq(false));

    SupportBundleFormData bundleData = new SupportBundleFormData();
    bundleData.filterPgAuditLogs = true;
    SupportBundleTaskParams params =
        new SupportBundleTaskParams(new SupportBundle(), bundleData, customer, universe);

    UniverseLogsComponent universeLogsComponent =
        new UniverseLogsComponent(
            mockUniverseInfoHandler,
            mockNodeUniverseManager,
            mockConfig,
            mockSupportBundleUtil,
            MockConfGetter);
    universeLogsComponent.downloadComponentBetweenDates(
        params, customer, universe, Paths.get(fakeBundlePath), startDate, endDate, node);

    File filteredPgLogGzip = tserverLogsPath.resolve("filtered_" + fileName).toFile();
    assertTrue(filteredPgLogGzip.exists());
    assertTrue(!sourcePgLogGzip.exists());
    return readGzipString(filteredPgLogGzip);
  }

  private void writeGzipString(File outputFile, String content) throws IOException {
    try (FileOutputStream fos = new FileOutputStream(outputFile);
        GZIPOutputStream gzipOutputStream = new GZIPOutputStream(fos)) {
      IOUtils.write(content, gzipOutputStream, StandardCharsets.UTF_8);
    }
  }

  private String readGzipString(File inputFile) throws IOException {
    try (FileInputStream fis = new FileInputStream(inputFile);
        GZIPInputStream gzipInputStream = new GZIPInputStream(fis)) {
      return IOUtils.toString(gzipInputStream, StandardCharsets.UTF_8);
    }
  }
}
