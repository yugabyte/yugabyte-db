// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.common.logging;

import static org.junit.Assert.assertEquals;
import static org.junit.Assert.assertTrue;

import ch.qos.logback.classic.LoggerContext;
import ch.qos.logback.classic.joran.JoranConfigurator;
import ch.qos.logback.classic.util.LogbackMDCAdapter;
import java.io.ByteArrayOutputStream;
import java.io.IOException;
import java.io.PrintStream;
import java.nio.file.Files;
import java.nio.file.Path;
import java.util.ArrayList;
import java.util.HashMap;
import java.util.List;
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
import org.slf4j.MarkerFactory;

/** Loads the logback configs. Other tests only use logback-test.xml. */
@RunWith(JUnitParamsRunner.class)
public class LogbackTest {

  private static final String[] PROPERTIES = {
    "log.override.path", "yb.cloud.enabled", "auditLogOutputToStdout", "auditLogOutputToFile"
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

  /** Logs an application and an audit entry, and returns what went to stdout. */
  private String log(String config) throws Exception {
    PrintStream stdout = System.out;
    ByteArrayOutputStream out = new ByteArrayOutputStream();
    System.setOut(new PrintStream(out, true));
    try {
      LoggerContext context = new LoggerContext();
      LogbackMDCAdapter mdc = new LogbackMDCAdapter();
      context.setMDCAdapter(mdc);
      JoranConfigurator configurator = new JoranConfigurator();
      configurator.setContext(context);
      configurator.doConfigure(getClass().getClassLoader().getResource(config));

      Logger logger = context.getLogger("com.yugabyte.yw.Example");
      logger.info("application entry");
      mdc.put("logType", "audit");
      logger.info(MarkerFactory.getMarker("audit"), "audit entry");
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

  private static Object[] settings() {
    List<Object[]> settings = new ArrayList<>();
    for (String config : List.of("logback.xml", "logback-sbt.xml")) {
      for (boolean cloud : new boolean[] {false, true}) {
        settings.add(new Object[] {config, cloud, null, null});
        for (boolean toStdout : new boolean[] {false, true}) {
          for (boolean toFile : new boolean[] {false, true}) {
            settings.add(new Object[] {config, cloud, toStdout, toFile});
          }
        }
      }
    }
    return settings.toArray();
  }

  @Test
  @Parameters(method = "settings")
  public void auditEntriesGoWhereConfigured(
      String config, boolean cloud, Boolean toStdout, Boolean toFile) throws Exception {
    System.setProperty("yb.cloud.enabled", String.valueOf(cloud));
    if (toStdout != null) {
      System.setProperty("auditLogOutputToStdout", String.valueOf(toStdout));
      System.setProperty("auditLogOutputToFile", String.valueOf(toFile));
    }

    String stdout = log(config);

    assertTrue(stdout.contains("application entry"));
    assertTrue(read("application.log").contains("application entry"));
    assertEquals(toStdout != null && toStdout, stdout.contains("audit entry"));
    assertEquals(toFile == null || toFile, read("audit.log").contains("audit entry"));
  }

  @Test
  @Parameters({"false", "true"})
  public void testsPrintTheirLogs(String cloud) throws Exception {
    System.setProperty("yb.cloud.enabled", cloud);

    assertTrue(log("logback-test.xml").contains("application entry"));
  }
}
