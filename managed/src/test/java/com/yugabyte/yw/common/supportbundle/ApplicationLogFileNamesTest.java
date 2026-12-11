// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.common.supportbundle;

import static org.junit.Assert.assertEquals;
import static org.junit.Assert.assertFalse;
import static org.junit.Assert.assertTrue;

import com.typesafe.config.Config;
import com.typesafe.config.ConfigFactory;
import com.yugabyte.yw.common.FakeDBApplication;
import com.yugabyte.yw.common.config.impl.SettableRuntimeConfigFactory;
import java.text.SimpleDateFormat;
import java.util.Map;
import java.util.regex.Pattern;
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
  private Config conf(String prefix, String rolloverPattern) {
    return ConfigFactory.parseMap(
            Map.of(
                "yb.logging.fileNamePrefix",
                prefix,
                "yb.logging.rollover_pattern",
                rolloverPattern))
        .withFallback(configFactory.staticApplicationConf());
  }

  private static boolean matches(ApplicationLogFileNames names, String fileName) {
    return Pattern.compile(names.getArchiveRegex()).matcher(fileName).matches();
  }

  private static String formatDate(ApplicationLogFileNames names, String fileName)
      throws Exception {
    SimpleDateFormat sdf = new SimpleDateFormat(names.getArchiveSdfPattern());
    return new SimpleDateFormat("yyyy-MM-dd HH").format(sdf.parse(fileName));
  }

  @Test
  public void testDefaultNames() throws Exception {
    ApplicationLogFileNames names = ApplicationLogFileNames.fromConfig(conf("", "yyyy-MM-dd"));

    assertEquals("application.log", names.getLiveLogName());
    assertEquals("'application-log-'yyyy-MM-dd", names.getArchiveSdfPattern());
    assertTrue(matches(names, "application-log-2026-08-19.gz"));
    assertTrue(matches(names, "application-log-2026-08-19.3.gz"));
    assertTrue(matches(names, "application-log-2026-08-19.3"));
    assertFalse(matches(names, "application.log"));
    assertFalse(matches(names, "yb-platform-application-log-2026-08-19.0.gz"));
    assertFalse(matches(names, "audit-log-2026-08-19.0.gz"));
    assertEquals("2026-08-19 00", formatDate(names, "application-log-2026-08-19.3.gz"));
  }

  @Test
  public void testPrefixedNames() throws Exception {
    ApplicationLogFileNames names =
        ApplicationLogFileNames.fromConfig(conf("yb.platform-", "yyyy-MM-dd"));

    assertEquals("yb.platform-application.log", names.getLiveLogName());
    assertTrue(matches(names, "yb.platform-application-log-2026-08-19.0.gz"));
    // The prefix is literal text, not a regex.
    assertFalse(matches(names, "ybXplatform-application-log-2026-08-19.0.gz"));
    assertFalse(matches(names, "application-log-2026-08-19.0.gz"));
    assertEquals("2026-08-19 00", formatDate(names, "yb.platform-application-log-2026-08-19.0.gz"));
  }

  @Test
  public void testRolloverPatternShapesArchiveNames() throws Exception {
    ApplicationLogFileNames names = ApplicationLogFileNames.fromConfig(conf("", "yyyy-MM-dd-HH"));

    assertTrue(matches(names, "application-log-2026-08-19-13.0.gz"));
    assertFalse(matches(names, "application-log-2026-08-19.0.gz"));
    assertEquals("2026-08-19 13", formatDate(names, "application-log-2026-08-19-13.0.gz"));
  }

  @Test
  public void testUnsupportedRolloverPatternUsesTheSupportBundleKeys() {
    String[] patterns = {
      // Fields yba_utils.sh can't convert to strptime.
      "yy-MM-dd",
      "yyyy-MM-dd'T'HH",
      "yyyy-MM-dd%HH",
      "yyyy-MM-dddd",
      "yyyy-MM-dd-dd",
      // Archives spanning more than a day, or with no year.
      "yyyy-MM",
      "MM-dd"
    };
    for (String pattern : patterns) {
      ApplicationLogFileNames names =
          ApplicationLogFileNames.fromConfig(conf("yb-platform-", pattern));

      assertEquals(pattern, "yb-platform-application.log", names.getLiveLogName());
      assertEquals(pattern, DEFAULT_REGEX, names.getArchiveRegex());
      assertEquals(pattern, DEFAULT_SDF, names.getArchiveSdfPattern());
    }
  }

  @Test
  public void testPrefixYbaUtilsCannotConvertUsesTheSupportBundleKeys() {
    for (String prefix : new String[] {"yb's-", "yb%d-"}) {
      ApplicationLogFileNames names =
          ApplicationLogFileNames.fromConfig(conf(prefix, "yyyy-MM-dd"));

      assertEquals(prefix + "application.log", names.getLiveLogName());
      assertEquals(DEFAULT_REGEX, names.getArchiveRegex());
      assertEquals(DEFAULT_SDF, names.getArchiveSdfPattern());
    }
  }

  @Test
  public void testGlobalRuntimeConfigDefaultsBuildTheNames() {
    // The support bundle code passes globalRuntimeConf(); untouched, it builds the names.
    ApplicationLogFileNames names =
        ApplicationLogFileNames.fromConfig(configFactory.globalRuntimeConf());

    assertEquals("application.log", names.getLiveLogName());
    assertEquals(
        "application\\-log\\-\\d{4}\\-\\d{2}\\-\\d{2}(\\.\\d+)?(\\.gz)?", names.getArchiveRegex());
  }

  @Test
  public void testRuntimeConfigOverrideWins() {
    String overrideRegex = "custom-log-\\d{8}(\\.gz)?";
    configFactory
        .globalRuntimeConf()
        .setValue(ApplicationLogFileNames.REGEX_PATTERN_KEY, overrideRegex);

    ApplicationLogFileNames names =
        ApplicationLogFileNames.fromConfig(configFactory.globalRuntimeConf());

    assertEquals(overrideRegex, names.getArchiveRegex());
    assertEquals(DEFAULT_SDF, names.getArchiveSdfPattern());
    assertEquals("application.log", names.getLiveLogName());
  }

  @Test
  public void testConfigFileOverrideWins() {
    // As set in application.conf or by the installer, before the keys became runtime config.
    Config conf =
        ConfigFactory.parseString(
                ApplicationLogFileNames.SDF_PATTERN_KEY + " = \"'custom-log-'yyyyMMdd\"")
            .withFallback(conf("yb-platform-", "yyyy-MM-dd"));

    ApplicationLogFileNames names = ApplicationLogFileNames.fromConfig(conf);

    // Overriding one key reads the other from config too, so the two stay a matching pair.
    assertEquals("'custom-log-'yyyyMMdd", names.getArchiveSdfPattern());
    assertEquals(DEFAULT_REGEX, names.getArchiveRegex());
  }
}
