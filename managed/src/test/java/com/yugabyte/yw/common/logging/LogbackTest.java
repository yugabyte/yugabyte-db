// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.common.logging;

import static org.junit.Assert.assertEquals;
import static org.junit.Assert.assertFalse;
import static org.junit.Assert.assertTrue;

import ch.qos.logback.classic.LoggerContext;
import ch.qos.logback.classic.joran.JoranConfigurator;
import ch.qos.logback.classic.util.LogbackMDCAdapter;
import com.fasterxml.jackson.databind.JsonNode;
import java.io.ByteArrayOutputStream;
import java.io.IOException;
import java.io.PrintStream;
import java.nio.file.Files;
import java.nio.file.Path;
import java.util.HashMap;
import java.util.Map;
import junitparams.JUnitParamsRunner;
import junitparams.Parameters;
import org.junit.After;
import org.junit.Before;
import org.junit.Rule;
import org.junit.Test;
import org.junit.rules.TemporaryFolder;
import org.junit.runner.RunWith;
import org.slf4j.Logger;
import play.libs.Json;

/** The production logback.xml, which other tests replace with logback-test.xml. */
@RunWith(JUnitParamsRunner.class)
public class LogbackTest {

  private static final String EXPORT = "yb.yba_otel_collector.log_export.enabled";
  private static final String[] PROPERTIES = {
    "log.override.path",
    "yb.cloud.enabled",
    "auditLogOutputToStdout",
    "auditLogOutputToFile",
    EXPORT
  };

  @Rule public TemporaryFolder folder = new TemporaryFolder();

  private final Map<String, String> saved = new HashMap<>();

  @Before
  public void setUp() {
    for (String key : PROPERTIES) {
      saved.put(key, System.getProperty(key));
      System.clearProperty(key);
    }
    System.setProperty("log.override.path", folder.getRoot().toString());
  }

  @After
  public void tearDown() {
    saved.forEach(
        (key, value) -> {
          if (value == null) {
            System.clearProperty(key);
          } else {
            System.setProperty(key, value);
          }
        });
  }

  /** Logs an error, a trace and an audit entry, and returns what went to stdout. */
  private String log() throws Exception {
    PrintStream stdout = System.out;
    ByteArrayOutputStream out = new ByteArrayOutputStream();
    System.setOut(new PrintStream(out, true));
    try {
      LoggerContext context = new LoggerContext();
      LogbackMDCAdapter mdc = new LogbackMDCAdapter();
      context.setMDCAdapter(mdc);
      JoranConfigurator configurator = new JoranConfigurator();
      configurator.setContext(context);
      configurator.doConfigure(getClass().getClassLoader().getResource("logback.xml"));

      Logger logger = context.getLogger("com.yugabyte.yw.Example");
      mdc.put("correlation-id", "c-1");
      logger.error("two\nlines", new IllegalStateException("boom"));
      logger.trace("below the level");
      mdc.put("logType", "audit");
      logger.info("audit entry");
      context.stop();
    } finally {
      System.setOut(stdout);
    }
    return out.toString();
  }

  private String read(String file) throws IOException {
    Path path = folder.getRoot().toPath().resolve(file);
    return Files.exists(path) ? Files.readString(path) : "";
  }

  @Test
  @Parameters({
    "false, false, false",
    "false, false, true",
    "false, true, false",
    "false, true, true",
    "true, false, false",
    "true, false, true",
    "true, true, false",
    "true, true, true"
  })
  public void auditEntriesGoWhereConfigured(String cloud, boolean toStdout, boolean toFile)
      throws Exception {
    System.setProperty("yb.cloud.enabled", cloud);
    System.setProperty("auditLogOutputToStdout", String.valueOf(toStdout));
    System.setProperty("auditLogOutputToFile", String.valueOf(toFile));

    String stdout = log();

    assertTrue(stdout.contains("lines"));
    assertEquals(toStdout, stdout.contains("audit entry"));
    assertEquals(toFile, read("audit.log").contains("audit entry"));
  }

  @Test
  public void exportWritesWhatAManagedYbaPrintsExceptAuditEntries() throws Exception {
    System.setProperty(EXPORT, "true");
    System.setProperty("auditLogOutputToStdout", "true");

    log();

    String export = read("yba-export.json");
    assertEquals(export, 1, export.lines().count());
    JsonNode entry = Json.parse(export);
    assertEquals("ERROR", entry.get("level").asText());
    assertEquals("c-1", entry.get("correlation-id").asText());
    assertEquals("com.yugabyte.yw.Example", entry.at("/logger/name").asText());
    assertEquals("LogbackTest.java", entry.at("/logger/file").asText());
    assertTrue(entry.at("/logger/line").isNumber());
    assertTrue(entry.get("message").asText().startsWith("two\nlines\njava.lang.IllegalState"));
    assertTrue(entry.has("@timestamp"));
  }

  @Test
  public void withoutExportThereIsNoFile() throws Exception {
    log();

    assertTrue(read("application.log").contains("lines"));
    assertFalse(Files.exists(folder.getRoot().toPath().resolve("yba-export.json")));
  }
}
