// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.common.supportbundle;

import static org.junit.Assert.assertEquals;
import static org.junit.Assert.assertFalse;
import static org.junit.Assert.assertTrue;

import com.typesafe.config.Config;
import com.typesafe.config.ConfigFactory;
import com.yugabyte.yw.common.FakeDBApplication;
import com.yugabyte.yw.common.config.GlobalConfKeys;
import com.yugabyte.yw.common.config.impl.SettableRuntimeConfigFactory;
import java.text.SimpleDateFormat;
import java.util.Map;
import org.junit.Before;
import org.junit.Test;

public class ApplicationLogFileNamesTest extends FakeDBApplication {

  private static final String DEFAULT_REGEX =
      "application-log-\\d{4}-\\d{2}-\\d{2}(\\.\\d+)?(\\.gz)?";
  private static final String DEFAULT_SDF = "'application-log-'yyyy-MM-dd";

  private SettableRuntimeConfigFactory configFactory;

  @Before
  public void setUp() {
    configFactory = app.injector().instanceOf(SettableRuntimeConfigFactory.class);
  }

  // The application's config, so the support bundle keys keep their reference.conf origin.
  private Config conf(String prefix) {
    return ConfigFactory.parseMap(
            Map.of(GlobalConfKeys.applicationLogFileNamePrefix.getKey(), prefix))
        .withFallback(configFactory.staticApplicationConf());
  }

  private static void assertNames(
      ApplicationLogFileNames names, String liveLogName, String regex, String sdfPattern) {
    assertEquals(liveLogName, names.getLiveLogName());
    assertEquals(regex, names.getArchiveRegex());
    assertEquals(sdfPattern, names.getArchiveSdfPattern());
  }

  @Test
  public void testNoPrefixUsesTheSupportBundleKeys() {
    assertNames(
        ApplicationLogFileNames.fromConfig(configFactory.globalRuntimeConf()),
        "application.log",
        DEFAULT_REGEX,
        DEFAULT_SDF);
  }

  @Test
  public void testPrefixedNames() throws Exception {
    ApplicationLogFileNames names = ApplicationLogFileNames.fromConfig(conf("yb.platform-"));
    String regex = names.getArchiveRegex();

    assertEquals("yb.platform-application.log", names.getLiveLogName());
    assertTrue("yb.platform-application-log-2026-08-19.gz".matches(regex));
    assertTrue("yb.platform-application-log-2026-08-19.3.gz".matches(regex));
    assertTrue("yb.platform-application-log-2026-08-19.3".matches(regex));
    assertFalse("yb.platform-application.log".matches(regex));
    assertFalse("application-log-2026-08-19.0.gz".matches(regex));
    // The prefix is literal text, not a regex.
    assertFalse("ybXplatform-application-log-2026-08-19.0.gz".matches(regex));
    assertEquals(
        new SimpleDateFormat("yyyy-MM-dd").parse("2026-08-19"),
        new SimpleDateFormat(names.getArchiveSdfPattern())
            .parse("yb.platform-application-log-2026-08-19.3.gz"));
  }

  @Test
  public void testPrefixYbaUtilsCannotConvertUsesTheSupportBundleKeys() {
    for (String prefix : new String[] {"yb's-", "yb%d-"}) {
      assertNames(
          ApplicationLogFileNames.fromConfig(conf(prefix)),
          prefix + "application.log",
          DEFAULT_REGEX,
          DEFAULT_SDF);
    }
  }

  @Test
  public void testPrefixWithDirectoryIsIgnored() {
    for (String prefix : new String[] {"yba/", "/tmp/yba-"}) {
      assertNames(
          ApplicationLogFileNames.fromConfig(conf(prefix)),
          "application.log",
          DEFAULT_REGEX,
          DEFAULT_SDF);
    }
  }

  @Test
  public void testRuntimeConfigOverrideWins() {
    String overrideRegex = "custom-log-\\d{8}(\\.gz)?";
    configFactory
        .globalRuntimeConf()
        .setValue(GlobalConfKeys.applicationLogFileNamePrefix.getKey(), "yb-platform-");
    configFactory
        .globalRuntimeConf()
        .setValue(GlobalConfKeys.supportBundleApplicationLogsRegexPattern.getKey(), overrideRegex);

    // Overriding one key reads both from config.
    assertNames(
        ApplicationLogFileNames.fromConfig(configFactory.globalRuntimeConf()),
        "yb-platform-application.log",
        overrideRegex,
        DEFAULT_SDF);
  }

  @Test
  public void testConfigFileOverrideWins() {
    // As set in application.conf or by the installer, before the keys became runtime config.
    Config conf =
        ConfigFactory.parseString(
                GlobalConfKeys.supportBundleApplicationLogsSdfPattern.getKey()
                    + " = \"'custom-log-'yyyyMMdd\"")
            .withFallback(conf("yb-platform-"));

    // Overriding one key reads both from config.
    assertNames(
        ApplicationLogFileNames.fromConfig(conf),
        "yb-platform-application.log",
        DEFAULT_REGEX,
        "'custom-log-'yyyyMMdd");
  }
}
