// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.common.supportbundle;

import static org.junit.Assert.assertEquals;
import static org.junit.Assert.assertFalse;
import static org.junit.Assert.assertTrue;

import com.typesafe.config.Config;
import com.typesafe.config.ConfigFactory;
import com.yugabyte.yw.common.FakeDBApplication;
import com.yugabyte.yw.models.RuntimeConfigEntry;
import java.text.SimpleDateFormat;
import java.util.HashMap;
import java.util.Map;
import java.util.regex.Pattern;
import org.junit.Test;

public class ApplicationLogFileNamesTest extends FakeDBApplication {

  private static final String OVERRIDE_REGEX = "custom-log-\\d{8}(\\.gz)?";
  private static final String OVERRIDE_SDF = "'custom-log-'yyyyMMdd";

  private static Config conf(String prefix, String rolloverPattern) {
    Map<String, String> values = new HashMap<>();
    values.put("yb.logging.fileNamePrefix", prefix);
    values.put("yb.logging.rollover_pattern", rolloverPattern);
    values.put(ApplicationLogFileNames.REGEX_PATTERN_KEY, OVERRIDE_REGEX);
    values.put(ApplicationLogFileNames.SDF_PATTERN_KEY, OVERRIDE_SDF);
    return ConfigFactory.parseMap(values);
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
        ApplicationLogFileNames.fromConfig(conf("yb-platform-", "yyyy-MM-dd"));

    assertEquals("yb-platform-application.log", names.getLiveLogName());
    assertTrue(matches(names, "yb-platform-application-log-2026-08-19.0.gz"));
    assertFalse(matches(names, "application-log-2026-08-19.0.gz"));
    assertEquals("2026-08-19 00", formatDate(names, "yb-platform-application-log-2026-08-19.0.gz"));
  }

  @Test
  public void testRolloverPatternShapesArchiveNames() throws Exception {
    ApplicationLogFileNames names = ApplicationLogFileNames.fromConfig(conf("", "yyyy-MM-dd-HH"));

    assertTrue(matches(names, "application-log-2026-08-19-13.0.gz"));
    assertFalse(matches(names, "application-log-2026-08-19.0.gz"));
    assertEquals("2026-08-19 13", formatDate(names, "application-log-2026-08-19-13.0.gz"));
  }

  @Test
  public void testPrefixIsTakenLiterally() throws Exception {
    // Regex and date pattern metacharacters in a prefix must not change what is matched.
    String prefix = "a.b+'c'%-";
    ApplicationLogFileNames names = ApplicationLogFileNames.fromConfig(conf(prefix, "yyyy-MM-dd"));

    String archive = prefix + "application-log-2026-08-19.0.gz";
    assertTrue(matches(names, archive));
    assertFalse(matches(names, "aXb+'c'%-application-log-2026-08-19.0.gz"));
    assertEquals("2026-08-19 00", formatDate(names, archive));
  }

  @Test
  public void testExplicitOverridesWin() {
    RuntimeConfigEntry.upsertGlobal(ApplicationLogFileNames.REGEX_PATTERN_KEY, OVERRIDE_REGEX);
    ApplicationLogFileNames names =
        ApplicationLogFileNames.fromConfig(conf("yb-platform-", "yyyy-MM-dd"));

    assertEquals(OVERRIDE_REGEX, names.getArchiveRegex());
    // Each key is independent, and the live log name always follows the prefix.
    assertEquals("'yb-platform-application-log-'yyyy-MM-dd", names.getArchiveSdfPattern());
    assertEquals("yb-platform-application.log", names.getLiveLogName());

    RuntimeConfigEntry.upsertGlobal(ApplicationLogFileNames.SDF_PATTERN_KEY, OVERRIDE_SDF);
    assertEquals(
        OVERRIDE_SDF,
        ApplicationLogFileNames.fromConfig(conf("yb-platform-", "yyyy-MM-dd"))
            .getArchiveSdfPattern());
  }
}
