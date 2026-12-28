// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.common;

import static com.yugabyte.yw.common.ShellProcessHandler.YB_LOGS_MAX_MSG_SIZE;
import static org.hamcrest.CoreMatchers.allOf;
import static org.hamcrest.CoreMatchers.containsString;
import static org.hamcrest.CoreMatchers.equalTo;
import static org.hamcrest.CoreMatchers.notNullValue;
import static org.junit.Assert.assertNotEquals;
import static org.junit.Assert.assertThat;
import static org.junit.Assert.assertThrows;
import static org.mockito.ArgumentMatchers.eq;
import static org.mockito.Mockito.when;

import ch.qos.logback.classic.Level;
import ch.qos.logback.classic.Logger;
import ch.qos.logback.classic.spi.ILoggingEvent;
import ch.qos.logback.core.read.ListAppender;
import com.typesafe.config.Config;
import com.yugabyte.yw.common.config.GlobalConfKeys;
import com.yugabyte.yw.common.config.RuntimeConfGetter;
import com.yugabyte.yw.common.config.RuntimeConfigFactory;
import java.io.File;
import java.io.IOException;
import java.io.InputStream;
import java.nio.file.Files;
import java.nio.file.Path;
import java.nio.file.Paths;
import java.time.Duration;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.Collections;
import java.util.HashMap;
import java.util.List;
import java.util.Map;
import java.util.stream.Collectors;
import junit.framework.TestCase;
import org.apache.commons.io.FileUtils;
import org.junit.After;
import org.junit.Before;
import org.junit.Test;
import org.junit.runner.RunWith;
import org.mockito.Mock;
import org.mockito.junit.MockitoJUnitRunner;
import org.slf4j.LoggerFactory;

@RunWith(MockitoJUnitRunner.class)
public class ShellProcessHandlerTest extends TestCase {
  private ShellProcessHandler shellProcessHandler;

  @Mock RuntimeConfigFactory mockRuntimeConfigFactory;

  @Mock Config mockConfig;

  @Mock PlatformScheduler mockPlatformScheduler;

  @Mock RuntimeConfGetter runtimeConfGetter;

  // A new directory per test: sbt can run this class in two forks at once, and the tests count
  // and delete the files in it.
  private static final Path TMP_ROOT = Paths.get("/tmp/yugaware_tests");
  private String tmpStoragePath;
  static final String COMMAND_OUTPUT_LOGS_DELETE = "yb.logs.cmdOutputDelete";

  @Before
  public void beforeTest() throws IOException {
    // No DB here, so redaction must not load telemetry providers.
    RedactingService.setTelemetrySecretsForTesting(Collections.emptyList());
    Files.createDirectories(TMP_ROOT);
    tmpStoragePath = Files.createTempDirectory(TMP_ROOT, "spht_").toString();
    when(mockConfig.getString("yb.devops.home")).thenReturn(tmpStoragePath);
    when(mockRuntimeConfigFactory.globalRuntimeConf()).thenReturn(mockConfig);
    when(mockConfig.getBoolean(COMMAND_OUTPUT_LOGS_DELETE)).thenReturn(true);
    when(mockConfig.getBytes(YB_LOGS_MAX_MSG_SIZE)).thenReturn(2000L);
    when(runtimeConfGetter.getGlobalConf(eq(GlobalConfKeys.ybTmpDirectoryPath))).thenReturn("/tmp");
    when(runtimeConfGetter.getGlobalConf(eq(GlobalConfKeys.nodeAgentConnectionKeepAliveTime)))
        .thenReturn(Duration.ofSeconds(10));
    when(runtimeConfGetter.getGlobalConf(eq(GlobalConfKeys.nodeAgentConnectionKeepAliveTimeout)))
        .thenReturn(Duration.ofSeconds(10));
    when(runtimeConfGetter.getGlobalConf(eq(GlobalConfKeys.nodeAgentDescribePollDeadline)))
        .thenReturn(Duration.ofSeconds(2));
    when(runtimeConfGetter.getGlobalConf(eq(GlobalConfKeys.nodeAgentServerRequestLogLevel)))
        .thenReturn(-1);
    when(runtimeConfGetter.getGlobalConf(eq(GlobalConfKeys.keepSensitiveShellOutputInMemory)))
        .thenReturn(true);
    ShellLogsManager shellLogsManager =
        new ShellLogsManager(mockPlatformScheduler, mockRuntimeConfigFactory, runtimeConfGetter);
    shellProcessHandler = new ShellProcessHandler(mockConfig, runtimeConfGetter, shellLogsManager);
  }

  @After
  public void tearDown() throws IOException {
    RedactingService.setTelemetrySecretsForTesting(null);
    FileUtils.deleteDirectory(new File(tmpStoragePath));
  }

  @Test
  public void testRunWithValidCommandAndDevopsHome() {
    List<String> command = new ArrayList<String>();
    command.add("pwd");
    ShellResponse response = shellProcessHandler.run(command, new HashMap<>());
    assertEquals(0, response.code);
    assertThat(response.message, allOf(notNullValue(), containsString(tmpStoragePath)));
    assertEquals(response.message.trim(), response.message);
  }

  @Test
  public void testPartialLineOutput() throws IOException {
    List<String> command = new ArrayList<String>();
    String partialLineCmd = "printf foo && sleep 1 && printf bar";
    String fileName = createTestShellScript(partialLineCmd);
    command.add(fileName);
    ShellResponse response = shellProcessHandler.run(command, new HashMap<>());
    assertEquals(0, response.code);
    assertEquals(response.message.trim(), "foobar");
  }

  @Test
  public void testRunWithInvalidDevopsHome() {
    when(mockConfig.getString("yb.devops.home")).thenReturn("/foo");
    List<String> command = new ArrayList<String>();
    command.add("pwd");
    ShellResponse response = shellProcessHandler.run(command, new HashMap<>());
    assertEquals(-1, response.code);
    assertThat(
        response.message,
        allOf(
            notNullValue(),
            equalTo(
                "Cannot run program \"pwd\" (in directory \"/foo\"): "
                    + "error=2, No such file or directory")));
  }

  @Test
  public void testRunWithInvalidCommand() throws IOException {
    String testCmd = ">&2 echo error; sleep 2; echo foobar; sleep 2; echo more; exit 255";
    String fileName = createTestShellScript(testCmd);
    List<String> command = new ArrayList<String>();
    command.add(fileName);
    ShellResponse response = shellProcessHandler.run(command, new HashMap<>());
    assertEquals(255, response.code);
    assertThat(response.message.trim(), allOf(notNullValue(), equalTo("error")));
  }

  private String createTestShellScript(String cmd) throws IOException {
    Path fileName = Files.createTempFile(Paths.get(tmpStoragePath), "yw_test", ".sh");
    Files.write(fileName, ("#/bin/bash\n" + cmd).getBytes());
    fileName.toFile().setExecutable(true);
    return fileName.toString();
  }

  @Test
  public void testLongCommand() throws IOException {
    String testCmd = "echo output; >&2 echo error; sleep 20";
    String fileName = createTestShellScript(testCmd);
    List<String> command = new ArrayList<String>();
    command.add(fileName);
    long startMs = System.currentTimeMillis();
    ShellResponse response =
        shellProcessHandler.run(
            command, ShellProcessContext.builder().logCmdOutput(true).timeoutSecs(5).build());
    long durationMs = System.currentTimeMillis() - startMs;
    assert (durationMs < 7000); // allow for some slack on loaded Jenkins servers
    assertNotEquals(0, response.code);
    // A timed-out command is SIGKILLed, so its exit code says nothing about why it was stuck. The
    // response must name the timeout and still carry the captured output.
    assertThat(
        response.message,
        allOf(
            notNullValue(), containsString("timed out after 5 seconds"), containsString("error")));
  }

  @Test
  public void testTimeoutKillsForkedChildren() throws IOException, InterruptedException {
    assertTimeoutKillsForkedChildren(ShellProcessContext.builder().logCmdOutput(true));
  }

  @Test
  public void testTimeoutOfSensitiveOutputKillsForkedChildren()
      throws IOException, InterruptedException {
    assertTimeoutKillsForkedChildren(ShellProcessContext.builder().sensitiveOutput(true));
  }

  private void assertTimeoutKillsForkedChildren(
      ShellProcessContext.ShellProcessContextBuilder context)
      throws IOException, InterruptedException {
    // The timeout path relies on destroyForcibly() reaping the whole tree: a child that outlives
    // the aborted parent keeps holding its resources - for YNP provisioning that is an ssh client
    // keeping the remote session open. Pin that, since nothing covered it before.
    Path pidFile = Paths.get(tmpStoragePath, "child.pid");
    String testCmd = String.format("sleep 300 & echo -n $! > %s; wait", pidFile);
    List<String> command = new ArrayList<>();
    command.add(createTestShellScript(testCmd));

    ShellResponse response = shellProcessHandler.run(command, context.timeoutSecs(2).build());
    assertNotEquals(0, response.code);

    long childPid = Long.parseLong(new String(Files.readAllBytes(pidFile)).trim());
    // destroyForcibly is asynchronous at the OS level; give the kill a moment to land.
    for (int i = 0;
        i < 50 && ProcessHandle.of(childPid).map(ProcessHandle::isAlive).orElse(false);
        i++) {
      Thread.sleep(100);
    }
    assertFalse(
        "forked child " + childPid + " outlived the timed-out parent",
        ProcessHandle.of(childPid).map(ProcessHandle::isAlive).orElse(false));
  }

  @Test
  public void testLoggedOutputRedactsYamlValuesBelowTheirKey() throws IOException {
    String yaml =
        "gflags:\n"
            + "  tserver:\n"
            + "    ycql_ldap_bind_passwd: plainSecret\n"
            + "      foldedSecret\n"
            + "    ldapServiceAccountPassword: |\n"
            + "      blockSecret\n"
            + "  - ycql_ldap_bind_passwd:\n"
            + "      nextLineSecret\n"
            + "    ysql_hba_conf_csv: host all all 0.0.0.0/0 ldap ldapbindpasswd=\"hbaSecret\n"
            + "      hbaFoldedSecret\"\n"
            + "    webserver_port: 9100\n";
    Path yamlFile = Files.write(Paths.get(tmpStoragePath, "values.yaml"), yaml.getBytes());
    Logger logger = (Logger) LoggerFactory.getLogger(ShellProcessHandler.class);
    Level level = logger.getLevel();
    ListAppender<ILoggingEvent> appender = new ListAppender<>();
    appender.start();
    logger.addAppender(appender);
    logger.setLevel(Level.DEBUG);
    try {
      shellProcessHandler.run(
          List.of("cat", yamlFile.toString()),
          ShellProcessContext.builder().logCmdOutput(true).build());
    } finally {
      logger.detachAppender(appender);
      logger.setLevel(level);
    }
    String logged =
        appender.list.stream()
            .map(ILoggingEvent::getFormattedMessage)
            .collect(Collectors.joining("\n"));
    assertThat(logged, containsString("    webserver_port: 9100"));
    for (String secret :
        List.of(
            "plainSecret",
            "foldedSecret",
            "blockSecret",
            "nextLineSecret",
            "hbaSecret",
            "hbaFoldedSecret")) {
      assertFalse(logged, logged.contains(secret));
    }
  }

  @Test
  public void testSensitiveOutputLeavesNoOutputFiles() throws IOException {
    File logsDir = new File(tmpStoragePath, "shell_logs");
    when(runtimeConfGetter.getGlobalConf(eq(GlobalConfKeys.ybTmpDirectoryPath)))
        .thenReturn(logsDir.getAbsolutePath());
    when(mockConfig.hasPath(ShellLogsManager.YB_LOGS_SHELL_OUTPUT_RETENTION_HOURS_KEY))
        .thenReturn(true);
    when(mockConfig.getInt(ShellLogsManager.YB_LOGS_SHELL_OUTPUT_RETENTION_HOURS_KEY))
        .thenReturn(1);

    shellProcessHandler.run(
        List.of("echo", "logged"), ShellProcessContext.builder().logCmdOutput(true).build());
    assertEquals(2, logsDir.list().length);

    shellProcessHandler.run(
        List.of("echo", "not logged"), ShellProcessContext.builder().logCmdOutput(false).build());
    assertEquals(4, logsDir.list().length);

    // The command counts the files while it runs: none is created for it.
    ShellResponse response =
        shellProcessHandler.run(
            List.of(createTestShellScript("ls -A " + logsDir + " | wc -l")),
            ShellProcessContext.builder().sensitiveOutput(true).build());
    assertEquals(0, response.code);
    assertEquals("4", response.message);
    assertEquals(4, logsDir.list().length);
  }

  @Test
  public void testSensitiveOutputKeepsOnlyTheEndOfLongStderr() throws IOException {
    // 3000 lines of 5 bytes on each stream; max_msg_size is 2000 bytes, and applies to stderr only.
    String testCmd = "for i in $(seq 1000 3999); do echo $i; >&2 echo $i; done";
    ShellProcessContext sensitive = ShellProcessContext.builder().sensitiveOutput(true).build();

    ShellResponse response =
        shellProcessHandler.run(List.of(createTestShellScript(testCmd + "; exit 0")), sensitive);
    assertEquals(0, response.code);
    assertEquals(3000, response.message.lines().count());

    response =
        shellProcessHandler.run(List.of(createTestShellScript(testCmd + "; exit 1")), sensitive);
    assertEquals(1, response.code);
    assertTrue(response.message.length() <= 2000);
    assertTrue(response.message.endsWith("3998\n3999"));
  }

  @Test
  public void testSensitiveOutputOfTimedOutCommand() throws IOException {
    String testCmd = "echo output; >&2 echo error; sleep 20";
    long startMs = System.currentTimeMillis();
    ShellResponse response =
        shellProcessHandler.run(
            List.of(createTestShellScript(testCmd)),
            ShellProcessContext.builder().sensitiveOutput(true).timeoutSecs(3).build());
    assertTrue(System.currentTimeMillis() - startMs < 8000);
    assertNotEquals(0, response.code);
    assertThat(
        response.message,
        allOf(containsString("timed out after 3 seconds"), containsString("error")));
  }

  @Test
  public void testSensitiveOutputOfManyMegabytesOnBothStreams() throws IOException {
    // stderr fills its pipe before anything is written to stdout, and each stream is many times the
    // size of a pipe, so the command only finishes if both pipes are read as they fill. fold writes
    // in small pieces, so the pipe is often empty for a moment: waiting long after such a pass,
    // such as a fixed 20 ms, leaves the writer blocked on a full pipe and takes over 5 s here.
    String testCmd =
        "head -c 8000000 /dev/zero | tr '\\0' e | fold -w 99 >&2;"
            + " head -c 8000000 /dev/zero | tr '\\0' o | fold -w 99";
    long startMs = System.currentTimeMillis();
    ShellResponse response =
        shellProcessHandler.run(
            List.of(createTestShellScript(testCmd)),
            ShellProcessContext.builder().sensitiveOutput(true).timeoutSecs(60).build());
    assertTrue(System.currentTimeMillis() - startMs < 3000);
    assertEquals(0, response.code);
    // 8000000 characters, and a newline after every 99 of them.
    assertEquals(8000000 + 8000000 / 99, response.message.length());
  }

  @Test(timeout = 10000)
  public void testOutputCollectorReadsABoundedAmountPerCall() throws IOException {
    // A stream that never runs dry, like a pipe that a process keeps full: each call must return,
    // so that the loop that waits for the process gets to its time check.
    InputStream endless =
        new InputStream() {
          @Override
          public int available() {
            return 1 << 20;
          }

          @Override
          public int read() {
            return 'x';
          }

          @Override
          public int read(byte[] b, int off, int len) {
            Arrays.fill(b, off, off + len, (byte) 'x');
            return len;
          }
        };
    ShellProcessHandler.OutputCollector collector =
        new ShellProcessHandler.OutputCollector(endless, 1000);
    assertTrue(collector.readAvailable());
    assertTrue(collector.readAvailable());
  }

  @Test
  public void testOutputCollectorPropagatesReadFailure() {
    InputStream failing =
        new InputStream() {
          @Override
          public int available() {
            return 1;
          }

          @Override
          public int read() throws IOException {
            throw new IOException("read failed");
          }
        };
    ShellProcessHandler.OutputCollector collector =
        new ShellProcessHandler.OutputCollector(failing, Long.MAX_VALUE);
    IOException e = assertThrows(IOException.class, collector::readAvailable);
    assertEquals("read failed", e.getMessage());
  }

  @Test
  public void testSensitiveOutputDoesNotWaitForAProcessHoldingItOpen() throws IOException {
    // The subshell exits at once, so the sleep is no longer a descendant of the command, and it
    // keeps the command's stdout and stderr open after the command exits.
    Path pidFile = Paths.get(tmpStoragePath, "orphan.pid");
    String testCmd = String.format("echo output; (sleep 60 & echo -n $! > %s)", pidFile);
    try {
      long startMs = System.currentTimeMillis();
      ShellResponse response =
          shellProcessHandler.run(
              List.of(createTestShellScript(testCmd)),
              ShellProcessContext.builder().sensitiveOutput(true).build());
      assertTrue(System.currentTimeMillis() - startMs < 2000);
      assertEquals(0, response.code);
      assertEquals("output", response.message);
    } finally {
      if (Files.exists(pidFile)) {
        long pid = Long.parseLong(new String(Files.readAllBytes(pidFile)).trim());
        ProcessHandle.of(pid).ifPresent(ProcessHandle::destroyForcibly);
      }
    }
  }

  @Test
  public void testAppLinesOfSensitiveOutputAreNotLogged() throws IOException {
    // The output, not the command line, holds the marker, as with query text read by ysqlsh.
    List<String> command = List.of(createTestShellScript("echo '[app] sentinel_''output'"));
    ShellProcessContext unlogged = ShellProcessContext.builder().logCmdOutput(false).build();
    ShellProcessContext sensitive = ShellProcessContext.builder().sensitiveOutput(true).build();
    assertTrue(loggedRun(command, unlogged).contains("[app] sentinel_output"));
    assertFalse(loggedRun(command, sensitive).contains("sentinel_output"));
    // Not even when logCmdOutput is set as well.
    ShellProcessContext sensitiveLogged =
        ShellProcessContext.builder().sensitiveOutput(true).logCmdOutput(true).build();
    assertFalse(loggedRun(command, sensitiveLogged).contains("sentinel_output"));
  }

  @Test
  public void testSensitiveOutputWithMemoryTurnedOffUsesFilesAndIsNotLogged() throws IOException {
    when(runtimeConfGetter.getGlobalConf(eq(GlobalConfKeys.keepSensitiveShellOutputInMemory)))
        .thenReturn(false);
    File logsDir = new File(tmpStoragePath, "shell_logs");
    when(runtimeConfGetter.getGlobalConf(eq(GlobalConfKeys.ybTmpDirectoryPath)))
        .thenReturn(logsDir.getAbsolutePath());
    when(mockConfig.hasPath(ShellLogsManager.YB_LOGS_SHELL_OUTPUT_RETENTION_HOURS_KEY))
        .thenReturn(true);
    when(mockConfig.getInt(ShellLogsManager.YB_LOGS_SHELL_OUTPUT_RETENTION_HOURS_KEY))
        .thenReturn(1);
    List<String> command = List.of(createTestShellScript("echo '[app] sentinel_''output'"));
    ShellProcessContext sensitive =
        ShellProcessContext.builder().sensitiveOutput(true).logCmdOutput(true).build();

    assertFalse(loggedRun(command, sensitive).contains("sentinel_output"));
    assertEquals(2, logsDir.list().length);
    ShellResponse response = shellProcessHandler.run(command, sensitive);
    assertEquals(0, response.code);
    assertEquals("[app] sentinel_output", response.message);
  }

  private String loggedRun(List<String> command, ShellProcessContext context) {
    Logger logger = (Logger) LoggerFactory.getLogger(ShellProcessHandler.class);
    Level level = logger.getLevel();
    ListAppender<ILoggingEvent> appender = new ListAppender<>();
    appender.start();
    logger.addAppender(appender);
    logger.setLevel(Level.DEBUG);
    try {
      shellProcessHandler.run(command, context);
    } finally {
      logger.detachAppender(appender);
      logger.setLevel(level);
    }
    return appender.list.stream()
        .map(ILoggingEvent::getFormattedMessage)
        .collect(Collectors.joining("\n"));
  }

  @Test
  public void testGetPythonErrMsg() {
    String errMsg =
        "<yb-python-error>{\"type\": \"YBOpsRuntimeError\","
            + "\"message\": \"Runtime error: Instance: i does not exist\","
            + "\"file\": \"/Users/test/code/yugabyte-db/managed/devops/venv/bin/ybcloud.py\","
            + "\"method\": \"<module>\", \"line\": 4}</yb-python-error>";
    String out = ShellProcessHandler.getPythonErrMsg(0, errMsg);
    assertNull(out);
    out = ShellProcessHandler.getPythonErrMsg(2, errMsg);
    assertEquals("YBOpsRuntimeError: Runtime error: Instance: i does not exist", out);
    out = ShellProcessHandler.getPythonErrMsg(2, "{}");
    assertNull(out);
  }

  @Test
  public void testRedactEnvVars() {
    Map<String, String> envVars = new HashMap<>();
    envVars.put(NodeAgentClient.NODE_AGENT_AUTH_TOKEN_ENV, "jwt");
    envVars.put("AWS_SECRET_ACCESS_KEY", "aws-secret");
    envVars.put("AZURE_CLIENT_SECRET", "azure-secret");
    envVars.put("OCI_PRIVATE_KEY_CONTENT", "oci-key");
    envVars.put("AZURE_RG", "my-rg");
    Map<String, String> redacted = ShellProcessHandler.redactEnvVars(envVars);
    assertEquals(
        RedactingService.SECRET_REPLACEMENT,
        redacted.get(NodeAgentClient.NODE_AGENT_AUTH_TOKEN_ENV));
    assertEquals(RedactingService.SECRET_REPLACEMENT, redacted.get("AWS_SECRET_ACCESS_KEY"));
    assertEquals(RedactingService.SECRET_REPLACEMENT, redacted.get("AZURE_CLIENT_SECRET"));
    assertEquals(RedactingService.SECRET_REPLACEMENT, redacted.get("OCI_PRIVATE_KEY_CONTENT"));
    assertEquals("my-rg", redacted.get("AZURE_RG"));
    // The original map passed to the process is not modified.
    assertEquals("jwt", envVars.get(NodeAgentClient.NODE_AGENT_AUTH_TOKEN_ENV));
  }
}
