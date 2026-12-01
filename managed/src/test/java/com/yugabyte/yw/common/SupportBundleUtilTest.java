// Copyright (c) YugabyteDB, Inc.
package com.yugabyte.yw.common;

import static org.junit.Assert.assertEquals;
import static org.junit.Assert.assertFalse;
import static org.junit.Assert.assertNotEquals;
import static org.junit.Assert.assertNotNull;
import static org.junit.Assert.assertNull;
import static org.junit.Assert.assertTrue;
import static org.mockito.ArgumentMatchers.any;
import static org.mockito.ArgumentMatchers.anyString;
import static org.mockito.Mockito.when;

import com.fasterxml.jackson.databind.JsonNode;
import com.typesafe.config.Config;
import com.typesafe.config.ConfigFactory;
import com.yugabyte.yw.commissioner.Common;
import com.yugabyte.yw.common.utils.Pair;
import com.yugabyte.yw.controllers.handlers.UniverseInfoHandler;
import com.yugabyte.yw.models.Customer;
import com.yugabyte.yw.models.Provider;
import com.yugabyte.yw.models.RuntimeConfigEntry;
import com.yugabyte.yw.models.ScopedRuntimeConfig;
import com.yugabyte.yw.models.Universe;
import com.yugabyte.yw.models.helpers.CloudInfoInterface;
import com.yugabyte.yw.models.helpers.CommonUtils;
import com.yugabyte.yw.models.helpers.NodeDetails;
import java.io.ByteArrayOutputStream;
import java.io.IOException;
import java.io.OutputStream;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.nio.file.Path;
import java.nio.file.Paths;
import java.text.ParseException;
import java.text.SimpleDateFormat;
import java.util.Arrays;
import java.util.Date;
import java.util.HashMap;
import java.util.List;
import java.util.Map;
import java.util.UUID;
import java.util.stream.Stream;
import java.util.zip.GZIPOutputStream;
import junitparams.JUnitParamsRunner;
import junitparams.Parameters;
import org.apache.commons.compress.archivers.tar.TarArchiveEntry;
import org.apache.commons.compress.archivers.tar.TarArchiveOutputStream;
import org.apache.commons.io.FileUtils;
import org.apache.commons.lang3.time.DateUtils;
import org.junit.After;
import org.junit.Before;
import org.junit.Test;
import org.junit.runner.RunWith;
import org.mockito.InjectMocks;
import org.mockito.MockedStatic;
import org.mockito.Mockito;
import org.mockito.MockitoAnnotations;
import play.libs.Json;

@RunWith(JUnitParamsRunner.class)
public class SupportBundleUtilTest extends FakeDBApplication {

  @InjectMocks SupportBundleUtil supportBundleUtil;
  public static final String universe_logs_regex_pattern =
      "((?:.*)(?:yb-)(?:master|tserver)(?:.*))(\\d{8}-\\d{6})\\.(?:.*)";
  public static final String postgres_logs_regex_pattern =
      "((?:.*)(?:postgresql)-)(\\d{4}-\\d{2}-\\d{2}_\\d{6})(?:.*)";
  public static final String connection_pooling_logs_regex_pattern =
      "((?:.*)(?:ysql-conn-mgr)-)(\\d{4}-\\d{2}-\\d{2}_\\d{6})(?:.*)";
  public static final String ybc_logs_regex_pattern =
      "((?:.*)(?:yb-)(?:controller(?:-server)?)(?:.*))(\\d{8}-\\d{6})(?:\\..*)?";

  private Path overriddenConfigTestDir;

  @Before
  public void setup() {
    MockitoAnnotations.initMocks(this);
    try {
      overriddenConfigTestDir =
          Files.createTempDirectory("support-bundle-overridden-runtime-config-test");
    } catch (IOException e) {
      throw new RuntimeException(e);
    }
  }

  @After
  public void tearDownOverriddenConfigTestDir() throws IOException {
    if (overriddenConfigTestDir != null) {
      FileUtils.deleteDirectory(overriddenConfigTestDir.toFile());
    }
  }

  @Test
  @Parameters({"2022-03-02,2022-03-07,5", "2021-12-28,2022-01-03,6"})
  public void testGetDateNDaysAgo(String dateBeforeStr, String dateAfterStr, String daysAgo)
      throws ParseException {
    SimpleDateFormat sdf = new SimpleDateFormat("yyyy-MM-dd");
    Date dateBefore = sdf.parse(dateBeforeStr);
    Date dateAfter = sdf.parse(dateAfterStr);
    Date outputDate = supportBundleUtil.getDateNDaysAgo(dateAfter, Integer.parseInt(daysAgo));
    assertEquals(dateBefore, outputDate);
  }

  @Test
  @Parameters({
    "2022-03-06 00:00,2022-03-06",
    "2022-03-06 10:30,2022-03-06",
    "2022-03-06 23:59,2022-03-06"
  })
  public void testGetDateWithoutTime(String dateTimeStr, String dateStr) throws ParseException {
    // Log file names carry no time of day, so any instant within a day must collapse to its
    // midnight. This is what makes the support bundle window include the whole start day.
    Date input = new SimpleDateFormat("yyyy-MM-dd HH:mm").parse(dateTimeStr);
    Date expected = new SimpleDateFormat("yyyy-MM-dd").parse(dateStr);
    assertEquals(expected, supportBundleUtil.getDateWithoutTime(input));
  }

  @Test
  @Parameters({
    "yb-support-bundle-random-universe-name-20220302112247.793-logs.tar.gz,2022-03-02",
    "yb-support-bundle-skurapati-gcp-uni-test-20210204152839.561-logs.tar.gz,2021-02-04"
  })
  public void testGetDateFromBundleFileName(String fileName, String dateStr) throws ParseException {
    SimpleDateFormat sdf = new SimpleDateFormat("yyyy-MM-dd");
    Date fileDate = sdf.parse(dateStr);
    Date outputDate = supportBundleUtil.getDateFromBundleFileName(fileName);
    assertEquals(fileDate, outputDate);
  }

  @Test
  @Parameters({
    "2022-01-02,2022-01-02,2022-02-05",
    "2022-01-15,2022-01-02,2022-02-05",
    "2022-02-05,2022-01-02,2022-02-05"
  })
  public void testCheckDateBetweenDates(String dateStr1, String dateStr2, String dateStr3)
      throws ParseException {
    SimpleDateFormat sdf = new SimpleDateFormat("yyyy-MM-dd");
    Date date1 = sdf.parse(dateStr1);
    Date date2 = sdf.parse(dateStr2);
    Date date3 = sdf.parse(dateStr3);
    boolean isBetween = supportBundleUtil.checkDateBetweenDates(date1, date2, date3);
    assertTrue(isBetween);
  }

  @Test
  public void testSortDatesWithPattern() throws ParseException {
    List<String> unsortedList =
        Arrays.asList(
            "2018-06-23", "2017-12-02", "2018-06-11", "2019-01-01", "2016-07-10", "2007-01-01");
    List<String> sortedList =
        Arrays.asList(
            "2007-01-01", "2016-07-10", "2017-12-02", "2018-06-11", "2018-06-23", "2019-01-01");
    List<String> outputList = supportBundleUtil.sortDatesWithPattern(unsortedList, "yyyy-MM-dd");
    assertEquals(outputList, sortedList);
  }

  @Test
  public void testFilterList() throws ParseException {
    String testRegexPattern = "application-log-\\d{4}-\\d{2}-\\d{2}\\.gz";
    List<String> unfilteredList =
        Arrays.asList(
            "application-log-2022-02-03.gz",
            "application-log-2022-02-04.gz",
            "application.log",
            "application-log-2022-02-05.gz");
    List<String> filteredList =
        Arrays.asList(
            "application-log-2022-02-03.gz",
            "application-log-2022-02-04.gz",
            "application-log-2022-02-05.gz");
    List<String> outputList =
        supportBundleUtil.filterList(unfilteredList, Arrays.asList(testRegexPattern));
    assertEquals(outputList, filteredList);
  }

  @Test
  public void testFilterListWithCompiledPatterns() throws ParseException {
    List<String> unfilteredList =
        Arrays.asList(
            "application-log-2022-02-03.gz",
            "application-log-2022-02-04.gz",
            "application.log",
            "application-log-2022-02-05.gz");
    List<String> filteredList =
        Arrays.asList(
            "application-log-2022-02-03.gz",
            "application-log-2022-02-04.gz",
            "application-log-2022-02-05.gz");
    List<String> outputList =
        supportBundleUtil.filterList(
            unfilteredList, Arrays.asList("application-log-\\d{4}-\\d{2}-\\d{2}\\.gz"));
    assertEquals(outputList, filteredList);
  }

  @Test
  public void testDeleteFile() throws ParseException {
    Path tmpFilePath = Paths.get(TestHelper.createTempFile("sample-data-to-delete"));
    supportBundleUtil.deleteFile(tmpFilePath);
    boolean isDeleted = Files.notExists(tmpFilePath);
    assertTrue(isDeleted);
  }

  @Test
  public void testExtractFileTypeFromFileNameAndRegex() throws ParseException {
    List<String> fileNameList =
        Arrays.asList(
            "/mnt/disk0/yb-data/tserver/logs/postgresql-2022-11-16_093918.log.gz",
            "/mnt/disk0/yb-data/tserver/logs/"
                + "yb-tserver.yb-dev-sahith-new-yb-tserver-1.root.log.INFO.20221116-093807.24.gz",
            "/mnt/disk0/yb-data/master/logs/"
                + "yb-master.yb-dev-sahith-new-yb-master-1.root.log.WARNING.20221116-093807.24.gz",
            "/mnt/disk0/yb-data/tserver/logs/ysql-conn-mgr-2024-12-24_065828.log.117963.gz",
            "yb-controller-server.ip-10-9-84-145.us-west-2.compute.internal.log.INFO."
                + "20260511-094842",
            "/mnt/ybc-data/controller/logs/yb-controller.u-n1.yugabyte.log.INFO."
                + "20220127-072322.1542.gz");
    List<String> expectedFileTypeList =
        Arrays.asList(
            "/mnt/disk0/yb-data/tserver/logs/postgresql-",
            "/mnt/disk0/yb-data/tserver/logs/"
                + "yb-tserver.yb-dev-sahith-new-yb-tserver-1.root.log.INFO.",
            "/mnt/disk0/yb-data/master/logs/"
                + "yb-master.yb-dev-sahith-new-yb-master-1.root.log.WARNING.",
            "/mnt/disk0/yb-data/tserver/logs/ysql-conn-mgr-",
            "yb-controller-server.ip-10-9-84-145.us-west-2.compute.internal.log.INFO.",
            "/mnt/ybc-data/controller/logs/yb-controller.u-n1.yugabyte.log.INFO.");

    for (int i = 0; i < fileNameList.size(); ++i) {
      List<String> fileRegexList =
          Arrays.asList(
              universe_logs_regex_pattern,
              postgres_logs_regex_pattern,
              connection_pooling_logs_regex_pattern,
              ybc_logs_regex_pattern);
      assertEquals(
          expectedFileTypeList.get(i),
          supportBundleUtil.extractFileTypeFromFileNameAndRegex(
              fileNameList.get(i), fileRegexList));
    }
  }

  @Test
  public void testExtractFileTypeFromFileNameAndCompiledPatterns() throws ParseException {
    String fileName = "/mnt/disk0/yb-data/tserver/logs/postgresql-2022-11-16_093918.log.gz";
    List<String> filePatterns = Arrays.asList(postgres_logs_regex_pattern);

    assertEquals(
        "/mnt/disk0/yb-data/tserver/logs/postgresql-",
        supportBundleUtil.extractFileTypeFromFileNameAndRegex(fileName, filePatterns));
  }

  @Test
  public void testExtractDateFromFileNameAndRegex() throws ParseException {
    SimpleDateFormat pgTs = new SimpleDateFormat("yyyy-MM-dd_HHmmss");
    SimpleDateFormat ybTs = new SimpleDateFormat("yyyyMMdd-HHmmss");

    List<String> fileNameList =
        Arrays.asList(
            "ysql-conn-mgr-2024-12-24_065828.log",
            "/mnt/disk0/yb-data/tserver/logs/ysql-conn-mgr-2024-12-24_065828.log.117963.gz",
            "/mnt/disk0/yb-data/tserver/logs/ysql-conn-mgr-2022-01-01_000000.log.117900",
            "yb-controller-server.ip-10-9-84-145.us-west-2.compute.internal.log.INFO."
                + "20260511-094842",
            "/mnt/d0/ybc-data/controller/logs/yb-controller-server.ip-10-9-84-145.us-west-2."
                + "compute.internal.log.INFO.20260511-094842.gz",
            "/mnt/ybc-data/controller/logs/yb-controller.u-n1.yugabyte.log.INFO."
                + "20220127-072322.1542.gz",
            "/mnt/disk0/yb-data/tserver/logs/postgresql-2022-11-16_093918.log.gz",
            "/mnt/disk0/yb-data/tserver/logs/postgresql-2021-12-31_000000.log.gz",
            "/mnt/disk0/yb-data/tserver/logs/postgresql-2020-01-01_000000.log.gz",
            "/mnt/disk0/yb-data/tserver/logs/"
                + "yb-tserver.yb-dev-sahith-new-yb-tserver-1.root.log.INFO.20221116-093807.24.gz",
            "/mnt/disk0/yb-data/master/logs/"
                + "yb-master.yb-dev-sahith-new-yb-master-1.root.log.INFO.20221116-093807.24.gz",
            "/mnt/disk0/yb-data/tserver/logs/"
                + "yb-tserver.yb-dev-sahith-new-yb-tserver-1.root.log.WARNING.20221116-093807.24",
            "/mnt/disk0/yb-data/master/logs/"
                + "yb-master.yb-dev-sahith-new-yb-master-1.root.log.WARNING.20221116-093807.24",
            "/mnt/disk0/20221116/yb-data/master/logs/"
                + "yb-master.yb-dev-sahith-new-yb-master-1.root.log.WARNING.20221117-093807.24",
            "/mnt/disk0/2022-11-16/yb-data/master/logs/"
                + "yb-master.yb-dev-sahith-new-yb-master-1.root.log.WARNING.20221117-093807.24");

    List<Date> expectedDates =
        Arrays.asList(
            pgTs.parse("2024-12-24_065828"),
            pgTs.parse("2024-12-24_065828"),
            pgTs.parse("2022-01-01_000000"),
            ybTs.parse("20260511-094842"),
            ybTs.parse("20260511-094842"),
            ybTs.parse("20220127-072322"),
            pgTs.parse("2022-11-16_093918"),
            pgTs.parse("2021-12-31_000000"),
            pgTs.parse("2020-01-01_000000"),
            ybTs.parse("20221116-093807"),
            ybTs.parse("20221116-093807"),
            ybTs.parse("20221116-093807"),
            ybTs.parse("20221116-093807"),
            ybTs.parse("20221117-093807"),
            ybTs.parse("20221117-093807"));

    for (int i = 0; i < fileNameList.size(); ++i) {
      List<String> fileRegexList =
          Arrays.asList(
              universe_logs_regex_pattern,
              postgres_logs_regex_pattern,
              connection_pooling_logs_regex_pattern,
              ybc_logs_regex_pattern);
      assertEquals(
          expectedDates.get(i),
          supportBundleUtil.extractDateFromFileNameAndRegex(fileNameList.get(i), fileRegexList));
    }
  }

  @Test
  public void testExtractDateTimeFromFileNameAndCompiledPatterns() throws ParseException {
    SimpleDateFormat ybTs = new SimpleDateFormat("yyyyMMdd-HHmmss");
    String fileName =
        "/mnt/disk0/yb-data/tserver/logs/"
            + "yb-tserver.yb-dev-sahith-new-yb-tserver-1.root.log.INFO.20221116-093807.24.gz";
    List<String> filePatterns = Arrays.asList(universe_logs_regex_pattern);

    assertEquals(
        ybTs.parse("20221116-093807"),
        supportBundleUtil.extractDateTimeFromFileNameAndRegex(fileName, filePatterns));
  }

  @Test
  public void testGetValidStartAndEndDatesPreservesCallerTime() throws Exception {
    Config config = ConfigFactory.parseString("yb.support_bundle.default_date_range = 7");
    SimpleDateFormat sdf = new SimpleDateFormat("yyyy-MM-dd HH:mm:ss");
    Date start = sdf.parse("2026-05-06 09:17:13");
    Date end = sdf.parse("2026-05-06 15:30:45");

    Pair<Date, Date> result = supportBundleUtil.getValidStartAndEndDates(config, start, end);

    assertEquals(start, result.getFirst());
    assertEquals(end, result.getSecond());
  }

  @Test
  public void testGetValidStartAndEndDatesDefaultRangeUsesCurrentTime() throws Exception {
    Config config = ConfigFactory.parseString("yb.support_bundle.default_date_range = 3");
    Date before = new Date();

    Pair<Date, Date> result = supportBundleUtil.getValidStartAndEndDates(config, null, null);

    Date after = new Date();
    assertFalse(result.getSecond().before(before));
    assertFalse(result.getSecond().after(after));
    assertEquals(DateUtils.addDays(result.getSecond(), -3), result.getFirst());
  }

  @Test
  public void testFilterFilePathsBetweenDatesWithTimeAwareRange() throws ParseException {
    SimpleDateFormat pgTs = new SimpleDateFormat("yyyy-MM-dd_HHmmss");
    SimpleDateFormat day = new SimpleDateFormat("yyyy-MM-dd");
    Date startDate = pgTs.parse("2022-11-18_140000");
    Date endDate = day.parse("2022-11-22");

    List<String> logPaths =
        Arrays.asList(
            "/mnt/disk0/yb-data/tserver/logs/postgresql-2022-11-18_120000.log.gz",
            "/mnt/disk0/yb-data/tserver/logs/postgresql-2022-11-18_160000.log.gz",
            "/mnt/disk0/yb-data/tserver/logs/postgresql-2022-11-19_000000.log.gz");

    List<String> filtered =
        supportBundleUtil.filterFilePathsBetweenDates(
            logPaths, Arrays.asList(postgres_logs_regex_pattern), startDate, endDate);

    assertEquals(3, filtered.size());
    String pgLogPrefix = "/mnt/disk0/yb-data/tserver/logs/postgresql-";
    assertTrue(filtered.contains(pgLogPrefix + "2022-11-18_120000.log.gz"));
    assertTrue(filtered.contains(pgLogPrefix + "2022-11-18_160000.log.gz"));
    assertTrue(filtered.contains(pgLogPrefix + "2022-11-19_000000.log.gz"));
  }

  @Test
  public void testFilterFilePathsBetweenDatesWithCompiledPatterns() throws ParseException {
    SimpleDateFormat ybTs = new SimpleDateFormat("yyyyMMdd-HHmmss");
    Date startDate = ybTs.parse("20221120-000000");
    Date endDate = ybTs.parse("20221122-000000");
    String fileTypePrefix = "/mnt/disk0/yb-data/tserver/logs/yb-tserver.test.log.INFO.";
    List<String> logPaths =
        Arrays.asList(
            fileTypePrefix + "20221120-000001.00",
            fileTypePrefix + "20221119-235959.00",
            fileTypePrefix + "20221119-120000.00",
            fileTypePrefix + "20221118-000000.00");
    List<String> patterns = Arrays.asList(universe_logs_regex_pattern);

    List<String> filtered =
        supportBundleUtil.filterFilePathsBetweenDates(logPaths, patterns, startDate, endDate);

    assertEquals(
        Arrays.asList(fileTypePrefix + "20221120-000001.00", fileTypePrefix + "20221119-235959.00"),
        filtered);
  }

  @Test
  public void testFilterFilePathsBetweenDatesIncludesOnlyOnePreStartFile() throws ParseException {
    SimpleDateFormat ybTs = new SimpleDateFormat("yyyyMMdd-HHmmss");
    Date startDate = ybTs.parse("20221120-000000");
    Date endDate = ybTs.parse("20221122-000000");
    String fileTypePrefix = "/mnt/disk0/yb-data/tserver/logs/yb-tserver.test.log.INFO.";
    List<String> logPaths =
        Arrays.asList(
            fileTypePrefix + "20221120-000001.00",
            fileTypePrefix + "20221119-235959.00",
            fileTypePrefix + "20221119-120000.00",
            fileTypePrefix + "20221118-000000.00");

    List<String> filtered =
        supportBundleUtil.filterFilePathsBetweenDates(
            logPaths, Arrays.asList(universe_logs_regex_pattern), startDate, endDate);

    assertEquals(
        Arrays.asList(fileTypePrefix + "20221120-000001.00", fileTypePrefix + "20221119-235959.00"),
        filtered);
  }

  @Test
  public void testFilterFilePathsBetweenDatesYbcLogs() throws ParseException {
    SimpleDateFormat ybTs = new SimpleDateFormat("yyyyMMdd-HHmmss");
    Date startDate = ybTs.parse("20260511-094800");
    Date endDate = ybTs.parse("20260511-100000");
    List<String> logPaths =
        Arrays.asList(
            "/mnt/d0/ybc-data/controller/logs/yb-controller-server.host.log.INFO."
                + "20260511-094842",
            "/mnt/d0/ybc-data/controller/logs/yb-controller-server.host.log.INFO."
                + "20260511-093000.gz",
            "/mnt/d0/ybc-data/controller/logs/yb-controller-server.host.log.INFO."
                + "20260510-120000");

    List<String> filtered =
        supportBundleUtil.filterFilePathsBetweenDates(
            logPaths, Arrays.asList(ybc_logs_regex_pattern), startDate, endDate);

    assertEquals(
        Arrays.asList(
            "/mnt/d0/ybc-data/controller/logs/yb-controller-server.host.log.INFO."
                + "20260511-094842",
            "/mnt/d0/ybc-data/controller/logs/yb-controller-server.host.log.INFO."
                + "20260511-093000.gz"),
        filtered);
  }

  @Test
  public void testFilterFilePathsBetweenDates() throws ParseException {
    Date startDate = new SimpleDateFormat("yyyy-MM-dd").parse("2022-11-18");
    Date endDate = new SimpleDateFormat("yyyy-MM-dd").parse("2022-11-22");
    List<String> unfilteredLogFilePaths =
        Arrays.asList(
            "/mnt/disk1/yb-data/yb-data/tserver/logs/postgresql-2022-11-23_000000.log.gz",
            "/mnt/disk0/yb-data/yb-data/tserver/logs/postgresql-2022-11-15_000000.log.gz",
            "/mnt/disk0/yb-data/tserver/logs/postgresql-2022-11-16_093918.log.gz",
            "/mnt/disk0/yb-data/tserver/logs/postgresql-2022-11-18_000000.log.gz",
            "/mnt/disk0/yb-data/tserver/logs/postgresql-2022-11-17_000000.log.gz",
            "/mnt/disk0/yb-data/tserver/logs/postgresql-2022-11-18_145526.log.gz",
            "/mnt/disk0/yb-data/tserver/logs/postgresql-2022-11-19_000000.log.gz",
            "/mnt/disk0/yb-data/tserver/logs/postgresql-2022-11-20_000000.log.gz",
            "/mnt/disk0/yb-data/tserver/logs/postgresql-2022-11-21_000000.log.gz",
            "/mnt/disk0/yb-data/tserver/logs/postgresql-2022-11-22_000000.log",
            "/mnt/disk0/yb-data/tserver/logs/ysql-conn-mgr-2024-12-24_065828.log.117963.gz",
            "/mnt/disk0/yb-data/tserver/logs/ysql-conn-mgr-2022-11-18_065828.log.117963.gz",
            "/mnt/disk0/yb-data/tserver/logs/ysql-conn-mgr-2022-11-17_055828.log.117963.gz",
            "/mnt/disk0/yb-data/tserver/logs/ysql-conn-mgr-2020-01-02_065828.log.117963",
            "/mnt/disk0/yb-data/tserver/logs/ysql-conn-mgr-2022-11-22_065828.log.117963",
            "/mnt/disk0/yb-data/tserver/logs/ysql-conn-mgr-2022-11-20_000000.log.117963.gz",
            "/mnt/disk0/yb-data/tserver/logs/ysql-conn-mgr-2022-11-20_000001.log.117963",
            "/mnt/disk0/yb-data/tserver/logs/yb-tserver.yb-dev-sahith-new-yb-tserver-1.root."
                + "log.INFO.20221114-000000.00.gz",
            "/mnt/disk0/yb-data/tserver/logs/yb-tserver.yb-dev-sahith-new-yb-tserver-1.root."
                + "log.INFO.20221116-000000.00.gz",
            "/mnt/disk0/yb-data/tserver/logs/yb-tserver.yb-dev-sahith-new-yb-tserver-1.root."
                + "log.INFO.20221116-093807.24.gz",
            "/mnt/disk0/yb-data/tserver/logs/yb-tserver.yb-dev-sahith-new-yb-tserver-1.root."
                + "log.INFO.20221121-000000.00.gz",
            "/mnt/disk0/yb-data/tserver/logs/yb-tserver.yb-dev-sahith-new-yb-tserver-1.root."
                + "log.INFO.20221118-145526.23",
            "/mnt/disk0/yb-data/tserver/logs/yb-tserver.yb-dev-sahith-new-yb-tserver-1.root."
                + "log.WARNING.20221116-093913.24.gz",
            "/mnt/disk0/yb-data/tserver/logs/yb-tserver.yb-dev-sahith-new-yb-tserver-1.root."
                + "log.WARNING.20221117-000000.01.gz",
            "/mnt/disk0/yb-data/tserver/logs/yb-tserver.yb-dev-sahith-new-yb-tserver-1.root."
                + "log.WARNING.20221117-000000.00.gz",
            "/mnt/disk0/yb-data/tserver/logs/yb-tserver.yb-dev-sahith-new-yb-tserver-1.root."
                + "log.WARNING.20221118-000000.00.gz",
            "/mnt/disk0/yb-data/tserver/logs/yb-tserver.yb-dev-sahith-new-yb-tserver-1.root."
                + "log.WARNING.20221118-145526.23",
            "/mnt/disk0/yb-data/tserver/logs/yb-tserver.yb-dev-sahith-new-yb-tserver-1.root."
                + "log.WARNING.20221120-000000.00",
            "/mnt/disk0/yb-data/tserver/logs/yb-tserver.yb-dev-sahith-new-yb-tserver-1.root."
                + "log.WARNING.20221122-000000.00",
            "/mnt/disk0/yb-data/tserver/logs/yb-tserver.yb-dev-sahith-new-yb-tserver-1.root."
                + "log.WARNING.20221123-000000.00");

    List<String> expectedLogFilePaths =
        Arrays.asList(
            "/mnt/disk0/yb-data/yb-data/tserver/logs/postgresql-2022-11-15_000000.log.gz",
            "/mnt/disk0/yb-data/tserver/logs/postgresql-2022-11-17_000000.log.gz",
            "/mnt/disk0/yb-data/tserver/logs/postgresql-2022-11-18_000000.log.gz",
            "/mnt/disk0/yb-data/tserver/logs/postgresql-2022-11-18_145526.log.gz",
            "/mnt/disk0/yb-data/tserver/logs/postgresql-2022-11-19_000000.log.gz",
            "/mnt/disk0/yb-data/tserver/logs/postgresql-2022-11-20_000000.log.gz",
            "/mnt/disk0/yb-data/tserver/logs/postgresql-2022-11-21_000000.log.gz",
            "/mnt/disk0/yb-data/tserver/logs/postgresql-2022-11-22_000000.log",
            "/mnt/disk0/yb-data/tserver/logs/ysql-conn-mgr-2022-11-18_065828.log.117963.gz",
            "/mnt/disk0/yb-data/tserver/logs/ysql-conn-mgr-2022-11-17_055828.log.117963.gz",
            "/mnt/disk0/yb-data/tserver/logs/ysql-conn-mgr-2022-11-20_000000.log.117963.gz",
            "/mnt/disk0/yb-data/tserver/logs/ysql-conn-mgr-2022-11-20_000001.log.117963",
            "/mnt/disk0/yb-data/tserver/logs/yb-tserver.yb-dev-sahith-new-yb-tserver-1.root."
                + "log.INFO.20221116-093807.24.gz",
            "/mnt/disk0/yb-data/tserver/logs/yb-tserver.yb-dev-sahith-new-yb-tserver-1.root."
                + "log.INFO.20221118-145526.23",
            "/mnt/disk0/yb-data/tserver/logs/yb-tserver.yb-dev-sahith-new-yb-tserver-1.root."
                + "log.INFO.20221121-000000.00.gz",
            "/mnt/disk0/yb-data/tserver/logs/yb-tserver.yb-dev-sahith-new-yb-tserver-1.root."
                + "log.WARNING.20221117-000000.01.gz",
            "/mnt/disk0/yb-data/tserver/logs/yb-tserver.yb-dev-sahith-new-yb-tserver-1.root."
                + "log.WARNING.20221118-000000.00.gz",
            "/mnt/disk0/yb-data/tserver/logs/yb-tserver.yb-dev-sahith-new-yb-tserver-1.root."
                + "log.WARNING.20221118-145526.23",
            "/mnt/disk0/yb-data/tserver/logs/yb-tserver.yb-dev-sahith-new-yb-tserver-1.root."
                + "log.WARNING.20221120-000000.00",
            "/mnt/disk0/yb-data/tserver/logs/yb-tserver.yb-dev-sahith-new-yb-tserver-1.root."
                + "log.WARNING.20221122-000000.00");

    List<String> filteredLogFilePaths =
        supportBundleUtil.filterFilePathsBetweenDates(
            unfilteredLogFilePaths,
            Arrays.asList(
                universe_logs_regex_pattern,
                postgres_logs_regex_pattern,
                connection_pooling_logs_regex_pattern),
            startDate,
            endDate);

    assertTrue(
        expectedLogFilePaths.containsAll(filteredLogFilePaths)
            && filteredLogFilePaths.containsAll(expectedLogFilePaths));
  }

  @Test
  public void testGetServiceAccountName() throws ParseException {
    // Use a real customer so the provider's customer_uuid FK is satisfied (Postgres enforces it;
    // H2 previously did not).
    Customer customer = ModelFactory.testCustomer();
    Provider testProvider =
        Provider.create(customer.getUuid(), Common.CloudType.kubernetes, "testProvider");

    Map<String, String> provConfig1 = new HashMap<String, String>();
    provConfig1.put("KUBECONFIG_SERVICE_ACCOUNT", "old service account");
    CloudInfoInterface.setCloudProviderInfoFromConfig(testProvider, provConfig1);
    assertEquals(
        "old service account",
        supportBundleUtil.getServiceAccountName(testProvider, mockKubernetesManager, null));

    Map<String, String> provConfig2 = new HashMap<String, String>();
    Map<String, String> envConfig = new HashMap<String, String>();

    CloudInfoInterface.setCloudProviderInfoFromConfig(testProvider, provConfig2);
    when(mockKubernetesManager.getKubeconfigUser(envConfig))
        .thenReturn("service-account-cluster-name");
    when(mockKubernetesManager.getKubeconfigCluster(envConfig)).thenReturn("cluster-name");
    assertEquals(
        "service-account",
        supportBundleUtil.getServiceAccountName(testProvider, mockKubernetesManager, envConfig));
  }

  private JsonNode readOverriddenConfig(String destDir) throws IOException {
    Path file = Paths.get(destDir, "overridden_runtime_config.json");
    assertTrue("expected " + file, Files.exists(file));
    String raw = Files.readString(file, StandardCharsets.UTF_8);
    JsonNode node = Json.parse(raw);
    assertTrue(node.isArray());
    return node;
  }

  private JsonNode findEntry(JsonNode array, String key, UUID scopeUuid) {
    for (JsonNode entry : array) {
      if (key.equals(entry.path("key").asText())
          && scopeUuid.toString().equals(entry.path("scopeUuid").asText())) {
        return entry;
      }
    }
    return null;
  }

  @Test
  public void testGetRuntimeConfigMetadata_writesOverriddenConfigs() throws IOException {
    Customer customer = ModelFactory.testCustomer("tc", "acme");
    Provider provider = ModelFactory.awsProvider(customer);
    Universe universe = ModelFactory.createUniverse("prod-universe", customer.getId());
    Customer otherCustomer = ModelFactory.testCustomer("ot", "other-co");

    RuntimeConfigEntry.upsertGlobal("yb.sb.startYear", "2024");
    RuntimeConfigEntry.upsert(customer, "yb.kms.allow_oci", "true");
    RuntimeConfigEntry.upsert(provider, "yb.task.max_threads", "8");
    RuntimeConfigEntry.upsert(universe, "yb.upgrade.vm_image", "false");
    RuntimeConfigEntry.upsert(otherCustomer, "yb.kms.allow_oci", "false");
    RuntimeConfigEntry.upsertGlobal("yb.security.secret", "super-secret-value");
    RuntimeConfigEntry.upsert(customer, "yb.api.mode.strict", "true");
    RuntimeConfigEntry.upsertGlobal("yb.metrics.auth_password", "prom-secret-password");

    String destDir = overriddenConfigTestDir.toString();
    supportBundleUtil.getRuntimeConfigMetadata(customer, destDir);

    JsonNode array = readOverriddenConfig(destDir);

    JsonNode global = findEntry(array, "yb.sb.startYear", ScopedRuntimeConfig.GLOBAL_SCOPE_UUID);
    assertNotNull(global);
    assertTrue(global.path("value").isTextual());
    assertEquals("2024", global.path("value").asText());
    assertEquals("GLOBAL", global.path("scopeType").asText());
    assertEquals("global", global.path("scopeName").asText());

    JsonNode customerEntry = findEntry(array, "yb.kms.allow_oci", customer.getUuid());
    assertNotNull(customerEntry);
    assertTrue(customerEntry.path("value").isTextual());
    assertEquals("true", customerEntry.path("value").asText());
    assertEquals("CUSTOMER", customerEntry.path("scopeType").asText());
    assertEquals("acme", customerEntry.path("scopeName").asText());

    JsonNode providerEntry = findEntry(array, "yb.task.max_threads", provider.getUuid());
    assertNotNull(providerEntry);
    assertTrue(providerEntry.path("value").isTextual());
    assertEquals("8", providerEntry.path("value").asText());
    assertEquals("PROVIDER", providerEntry.path("scopeType").asText());
    assertEquals(provider.getName(), providerEntry.path("scopeName").asText());

    JsonNode universeEntry = findEntry(array, "yb.upgrade.vm_image", universe.getUniverseUUID());
    assertNotNull(universeEntry);
    assertTrue(universeEntry.path("value").isTextual());
    assertEquals("false", universeEntry.path("value").asText());
    assertEquals("UNIVERSE", universeEntry.path("scopeType").asText());
    assertEquals("prod-universe", universeEntry.path("scopeName").asText());

    JsonNode secret = findEntry(array, "yb.security.secret", ScopedRuntimeConfig.GLOBAL_SCOPE_UUID);
    assertNotNull(secret);
    assertTrue(secret.path("value").isTextual());
    assertEquals(
        CommonUtils.getEmptiableMaskedValue("yb.security.secret", "super-secret-value"),
        secret.path("value").asText());
    assertNotEquals("super-secret-value", secret.path("value").asText());

    JsonNode apiMode = findEntry(array, "yb.api.mode.strict", customer.getUuid());
    assertNotNull(apiMode);
    assertTrue(apiMode.path("value").isTextual());
    assertEquals("true", apiMode.path("value").asText());

    JsonNode authPassword =
        findEntry(array, "yb.metrics.auth_password", ScopedRuntimeConfig.GLOBAL_SCOPE_UUID);
    assertNotNull(authPassword);
    assertTrue(authPassword.path("value").isTextual());
    assertEquals(
        CommonUtils.getEmptiableMaskedValue("yb.metrics.auth_password", "prom-secret-password"),
        authPassword.path("value").asText());
    assertNotEquals("prom-secret-password", authPassword.path("value").asText());

    assertNull(findEntry(array, "yb.kms.allow_oci", otherCustomer.getUuid()));
  }

  @Test
  public void testGetRuntimeConfigMetadata_emptyOverridesWritesEmptyArray() throws IOException {
    Customer customer = ModelFactory.testCustomer("em", "empty-co");
    String destDir = overriddenConfigTestDir.toString();
    supportBundleUtil.getRuntimeConfigMetadata(customer, destDir);
    JsonNode array = readOverriddenConfig(destDir);
    assertEquals(0, array.size());
  }

  @Test
  public void testGatherAndSaveAllMetadata_writesOverriddenConfigJson() throws IOException {
    Customer customer = ModelFactory.testCustomer("ga", "gather-all-co");
    Universe universe = ModelFactory.createUniverse("gather-universe", customer.getId());
    String destDir = overriddenConfigTestDir.toString();
    Date now = new Date();
    supportBundleUtil.gatherAndSaveAllMetadata(customer, universe, destDir, now, now);
    JsonNode array = readOverriddenConfig(destDir);
    assertTrue(array.isArray());
  }

  private String writeAndRead(String content) throws IOException {
    String path = overriddenConfigTestDir.resolve("k8s_output.yaml").toString();
    assertTrue(supportBundleUtil.writeKubectlOutputToFile(content, path));
    return Files.readString(Paths.get(path));
  }

  private static void assertNoLdapSecrets(String written) {
    for (String secret : List.of("master-secret", "tserver-secret", "hba-secret")) {
      assertFalse(written, written.contains(secret));
    }
  }

  // The metadata JSON is tree-redacted before saveMetadata; the free-text pass would cut the HBA
  // value, with its closing quote and comma, from ldapbindpasswd to the end of the line.
  @Test
  public void testSaveMetadataKeepsTreeRedactedHbaJsonParseable() throws IOException {
    JsonNode metadata =
        RedactingService.filterSecretFields(
            Json.parse(
                "{\"tserverGFlags\": {\"ysql_hba_conf_csv\": \"host all all 0.0.0.0/0 ldap"
                    + " ldapserver=ldap.example.com ldapbindpasswd=hba-secret"
                    + " ldapsearchattribute=uid\"}}"),
            RedactingService.RedactionTarget.LOGS);
    supportBundleUtil.saveMetadata(
        ModelFactory.testCustomer(),
        overriddenConfigTestDir.toString(),
        metadata,
        "universes.json");
    String written = Files.readString(overriddenConfigTestDir.resolve("universes.json"));
    assertEquals(metadata, Json.parse(written));
    assertNoLdapSecrets(written);
  }

  @Test
  public void testWriteKubectlOutputToFileHandlesNullAndRedactionFailure() throws IOException {
    String path = overriddenConfigTestDir.resolve("k8s_output.yaml").toString();
    // NativeKubernetesManager returns null for these commands.
    assertTrue(supportBundleUtil.writeKubectlOutputToFile(null, path));
    assertEquals("", Files.readString(Paths.get(path)));

    try (org.mockito.MockedStatic<HbaConfRedactor> redactor =
        org.mockito.Mockito.mockStatic(
            HbaConfRedactor.class, org.mockito.Mockito.CALLS_REAL_METHODS)) {
      redactor
          .when(() -> HbaConfRedactor.redactFreeText(org.mockito.ArgumentMatchers.anyString()))
          .thenThrow(new RuntimeException("dummy"));
      assertFalse(supportBundleUtil.writeKubectlOutputToFile("ycql_ldap_bind_passwd: s\n", path));
    }
    assertEquals(
        "Output withheld: redaction failed, see the YBA log.\n", Files.readString(Paths.get(path)));
  }

  @Test
  public void testWriteKubectlOutputToFileRedactsLdapGFlagsInHelmValues() throws IOException {
    String helmValues =
        String.join(
            "\n",
            "gflags:",
            "  master:",
            "    ycql_ldap_bind_passwd: master-secret",
            "  tserver:",
            "    ycql_ldap_bind_passwd: tserver-secret",
            "    ysql_enable_auth: \"true\"",
            "    ysql_hba_conf_csv: '\"host all all 0.0.0.0/0 ldap ldapserver=ldap.example.com"
                + " ldapbinddn=\"\"cn=admin,dc=example,dc=com\"\" ldapbindpasswd=hba-secret"
                + " ldapsearchattribute=uid\"'",
            "istioCompatibility:",
            "  enabled: false",
            "");
    String written = writeAndRead(helmValues);
    assertNoLdapSecrets(written);
    assertTrue(written, written.contains("ycql_ldap_bind_passwd: REDACTED"));
    assertTrue(written, written.contains("ldapserver=ldap.example.com"));
    assertTrue(written, written.contains("ysql_enable_auth: \"true\""));
    assertTrue(written, written.contains("istioCompatibility:\n  enabled: false"));
  }

  // Charts before PLAT-13974 pass the gflags as yb-tserver arguments in the container command,
  // which kubectl prints as a block scalar or as one double-quoted string.
  @Test
  public void testWriteKubectlOutputToFileRedactsLdapGFlagsInPodSpecBlockScalar()
      throws IOException {
    String podSpec =
        String.join(
            "\n",
            "    containers:",
            "    - command:",
            "      - /sbin/tini",
            "      - --",
            "      - /bin/bash",
            "      - -c",
            "      - |",
            "        exec ${YB_HOME}/bin/yb-tserver \\",
            "          --fs_data_dirs=/mnt/disk0 \\",
            "          --ycql_ldap_bind_passwd=\"tserver-secret\" \\",
            "          --ysql_hba_conf_csv=\"host all all 0.0.0.0/0 ldap"
                + " ldapserver=ldap.example.com ldapbindpasswd=hba-secret\" \\",
            "          --placement_cloud=kubernetes",
            "      image: quay.io/yugabyte/yugabyte:2.20.0.0-b1",
            "");
    String written = writeAndRead(podSpec);
    assertNoLdapSecrets(written);
    assertTrue(written, written.contains("--fs_data_dirs=/mnt/disk0"));
    assertTrue(written, written.contains("image: quay.io/yugabyte/yugabyte:2.20.0.0-b1"));
  }

  @Test
  public void testWriteKubectlOutputToFileRedactsLdapGFlagsInPodSpecQuotedString()
      throws IOException {
    String podSpec =
        "      - \"exec ${YB_HOME}/bin/yb-tserver \\\\\\n  --fs_data_dirs=/mnt/disk0 \\\\\\n"
            + "  --ycql_ldap_bind_passwd=\\\"tserver-secret\\\" \\\\\\n"
            + "  --ysql_hba_conf_csv=\\\"host all all 0.0.0.0/0 ldap ldapbindpasswd=hba-secret\\\""
            + " \\\\\\n  --placement_cloud=kubernetes\"\n"
            + "      image: quay.io/yugabyte/yugabyte:2.20.0.0-b1\n";
    String written = writeAndRead(podSpec);
    assertNoLdapSecrets(written);
    assertTrue(written, written.contains("image: quay.io/yugabyte/yugabyte:2.20.0.0-b1"));
  }

  @Test
  public void testServerConfThatFailsRedactionIsWithheld() throws IOException {
    Path conf = overriddenConfigTestDir.resolve("node-1/tserver/conf/server.conf");
    Files.createDirectories(conf.getParent());
    Files.write(conf, "--ycql_ldap_bind_passwd=dummy-ycql-pw\n".getBytes(StandardCharsets.UTF_8));
    Customer customer = ModelFactory.testCustomer("rf", "redaction-fail-co");
    Universe universe = ModelFactory.createUniverse("redaction-fail-universe", customer.getId());
    try (MockedStatic<RedactingService> redactingService =
        Mockito.mockStatic(RedactingService.class, Mockito.CALLS_REAL_METHODS)) {
      redactingService
          .when(() -> RedactingService.redactSensitiveInfoInString(anyString(), any(), any()))
          .thenThrow(new IllegalStateException());
      supportBundleUtil.redactSensitiveFilesInBundle(overriddenConfigTestDir.toString(), universe);
    }
    String content = new String(Files.readAllBytes(conf), StandardCharsets.UTF_8);
    assertFalse(content, content.contains("dummy-"));
    assertTrue(content, content.startsWith("Contents withheld"));
  }

  private static byte[] serverConfTar() throws IOException {
    ByteArrayOutputStream tar = new ByteArrayOutputStream();
    try (TarArchiveOutputStream out = new TarArchiveOutputStream(tar)) {
      for (String name : List.of("master", "tserver")) {
        byte[] conf = ("--ycql_ldap_bind_passwd=dummy-" + name + "-pw\n").getBytes();
        TarArchiveEntry entry = new TarArchiveEntry("node-1/" + name + "/conf/server.conf");
        entry.setSize(conf.length);
        out.putArchiveEntry(entry);
        out.write(conf);
        out.closeArchiveEntry();
      }
    }
    return tar.toByteArray();
  }

  private static byte[] gzip(byte[] data) throws IOException {
    ByteArrayOutputStream bytes = new ByteArrayOutputStream();
    try (OutputStream gz = new GZIPOutputStream(bytes)) {
      gz.write(data);
    }
    return bytes.toByteArray();
  }

  // Runs the GFlags download on the given .tar.gz bytes, with server.conf redaction failing, and
  // checks that neither archive is left and no file in the bundle holds a secret.
  private Path extractIntoBundle(byte[] tarGz) throws IOException {
    Path bundleDir = overriddenConfigTestDir.resolve("bundle");
    Files.createDirectories(bundleDir);
    Path archive = bundleDir.resolve("GFlags.tar.gz");
    Files.write(archive, tarGz);
    Customer customer = ModelFactory.testCustomer("ex", "extract-fail-co");
    Universe universe = ModelFactory.createUniverse("extract-fail-universe", customer.getId());
    UniverseInfoHandler universeInfoHandler = Mockito.mock(UniverseInfoHandler.class);
    when(universeInfoHandler.downloadNodeFile(any(), any(), any(), any(), any(), any()))
        .thenReturn(archive);
    try (MockedStatic<RedactingService> redactingService =
        Mockito.mockStatic(RedactingService.class, Mockito.CALLS_REAL_METHODS)) {
      redactingService
          .when(() -> RedactingService.redactSensitiveInfoInString(anyString(), any(), any()))
          .thenThrow(new IllegalStateException());
      supportBundleUtil.batchWiseDownload(
          universeInfoHandler,
          customer,
          universe,
          bundleDir,
          new NodeDetails(),
          archive,
          "/home/yugabyte",
          List.of("master/conf/server.conf", "tserver/conf/server.conf"),
          "GFlags",
          false);
    }
    assertFalse(Files.exists(archive));
    assertFalse(Files.exists(bundleDir.resolve("GFlags.tar")));
    try (Stream<Path> files = Files.walk(bundleDir)) {
      for (Path file : files.filter(Files::isRegularFile).toList()) {
        String content = new String(Files.readAllBytes(file), StandardCharsets.UTF_8);
        assertFalse(file + ": " + content, content.contains("dummy-"));
      }
    }
    return bundleDir;
  }

  @Test
  public void testFailedUnTarLeavesNoUnredactedServerConf() throws IOException {
    // The first entry, then the second header and part of its data: unTar throws after writing
    // the master server.conf.
    byte[] truncatedTar = Arrays.copyOf(serverConfTar(), 512 * 3 + 20);
    Path bundleDir = extractIntoBundle(gzip(truncatedTar));
    assertTrue(Files.exists(bundleDir.resolve("node-1/master/conf/server.conf")));
  }

  @Test
  public void testFailedUnGzipLeavesNoUnredactedServerConf() throws IOException {
    // A download cut short: unGzip throws after writing part of the plain tar.
    byte[] tarGz = gzip(serverConfTar());
    extractIntoBundle(Arrays.copyOf(tarGz, tarGz.length / 2));
  }

  @Test
  public void testWithholdAllServerConfsWithholdsEveryServerConf() throws IOException {
    List<Path> confs =
        List.of(
            overriddenConfigTestDir.resolve("node-1/master/conf/server.conf"),
            overriddenConfigTestDir.resolve("node-2/tserver/conf/server.conf"));
    for (Path conf : confs) {
      Files.createDirectories(conf.getParent());
      Files.write(conf, "--ycql_ldap_bind_passwd=dummy-pw\n".getBytes(StandardCharsets.UTF_8));
    }
    Path log = overriddenConfigTestDir.resolve("node-1/master/logs/yb-master.INFO");
    Files.createDirectories(log.getParent());
    Files.write(log, "started\n".getBytes(StandardCharsets.UTF_8));
    SupportBundleUtil.withholdAllServerConfs(overriddenConfigTestDir.toFile());
    for (Path conf : confs) {
      String content = new String(Files.readAllBytes(conf), StandardCharsets.UTF_8);
      assertTrue(content, content.startsWith("Contents withheld"));
    }
    assertEquals("started\n", new String(Files.readAllBytes(log), StandardCharsets.UTF_8));
  }
}
