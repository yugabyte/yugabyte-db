/*
 * Copyright 2019 YugabyteDB, Inc. and Contributors
 *
 * Licensed under the Polyform Free Trial License 1.0.0 (the "License"); you
 * may not use this file except in compliance with the License. You
 * may obtain a copy of the License at
 *
 *     https://github.com/YugaByte/yugabyte-db/blob/master/licenses/POLYFORM-FREE-TRIAL-LICENSE-1.0.0.txt
 */

package com.yugabyte.yw.common;

import static com.yugabyte.yw.common.ShellResponse.ERROR_CODE_EXECUTION_CANCELLED;
import static com.yugabyte.yw.common.ShellResponse.ERROR_CODE_GENERIC_ERROR;
import static com.yugabyte.yw.common.ShellResponse.ERROR_CODE_SUCCESS;

import com.fasterxml.jackson.core.type.TypeReference;
import com.google.common.annotations.VisibleForTesting;
import com.google.common.base.Joiner;
import com.google.inject.Inject;
import com.typesafe.config.Config;
import com.yugabyte.yw.common.RedactingService.RedactionTarget;
import com.yugabyte.yw.common.config.GlobalConfKeys;
import com.yugabyte.yw.common.config.RuntimeConfGetter;
import com.yugabyte.yw.common.logging.LogUtil;
import java.io.BufferedReader;
import java.io.ByteArrayInputStream;
import java.io.File;
import java.io.FileInputStream;
import java.io.FileNotFoundException;
import java.io.IOException;
import java.io.InputStream;
import java.io.InputStreamReader;
import java.io.SequenceInputStream;
import java.time.Duration;
import java.util.ArrayDeque;
import java.util.Arrays;
import java.util.Deque;
import java.util.Enumeration;
import java.util.HashMap;
import java.util.List;
import java.util.Map;
import java.util.UUID;
import java.util.concurrent.TimeUnit;
import java.util.regex.Matcher;
import java.util.regex.Pattern;
import java.util.stream.Collectors;
import javax.inject.Singleton;
import lombok.extern.slf4j.Slf4j;
import org.apache.commons.collections4.MapUtils;
import org.apache.commons.lang3.StringUtils;
import org.apache.commons.lang3.tuple.Pair;
import org.slf4j.MDC;
import org.slf4j.Marker;
import org.slf4j.MarkerFactory;
import play.libs.Json;

@Singleton
@Slf4j
public class ShellProcessHandler {

  private static final Duration DESTROY_GRACE_TIMEOUT = Duration.ofMinutes(5);
  // How long to wait before reading output kept in memory again when a pass found none. A process
  // that fills a pipe (64 KB) waits until it is read, and one writing fast fills it in well under
  // a millisecond, so the wait starts short after output was read and doubles while none comes.
  private static final long MIN_OUTPUT_POLL_MS = 1;
  private static final long MAX_OUTPUT_POLL_MS = 20;

  private final Config appConfig;
  private final RuntimeConfGetter confGetter;
  private final boolean cloudLoggingEnabled;
  private final ShellLogsManager shellLogsManager;

  static final Pattern ANSIBLE_FAIL_PAT =
      Pattern.compile(
          "(ybops\\.common\\.exceptions\\.YB[^\\s]+Error:.*? Playbook run.*?)with args.* (failed"
              + " with.*? [0-9]+)");
  static final Pattern ANSIBLE_FAILED_TASK_PAT =
      Pattern.compile("TASK\\s+\\[.+\\].*?(fatal:.*?FAILED.*|failed: (?!false).*)", Pattern.DOTALL);
  static final Pattern PYTHON_ERROR_PAT =
      Pattern.compile("(<yb-python-error>)(.*?)(</yb-python-error>)", Pattern.DOTALL);
  static final String ANSIBLE_IGNORING = "ignoring";
  static final String YB_LOGS_MAX_MSG_SIZE = "yb.logs.max_msg_size";
  // GRPC and Node Agent environment variables.
  static final String GRPC_KEEPALIVE_TIME_MS_ENV = "grpc_keepalive_time_ms";
  static final String GRPC_KEEPALIVE_TIMEOUT_MS_ENV = "grpc_keepalive_timeout_ms";
  static final String NODE_AGENT_DESCRIBE_POLL_DEADLINE_MS_ENV =
      "node_agent_describe_poll_deadline";
  static final String NODE_AGENT_REQUEST_LOG_LEVEL = "node_agent_request_log_level";
  // Env vars whose values are redacted when yb.log.logEnvVars is on, e.g. the node agent JWT and
  // cloud provider credentials such as AWS_SECRET_ACCESS_KEY or AZURE_CLIENT_SECRET.
  private static final Pattern SENSITIVE_ENV_VAR_PAT =
      Pattern.compile(
          ".*(TOKEN|SECRET|PASSWORD|PASSWD|CREDENTIAL|PRIVATE|_KEY).*", Pattern.CASE_INSENSITIVE);

  @Inject
  public ShellProcessHandler(
      Config appConfig, RuntimeConfGetter confGetter, ShellLogsManager shellLogsManager) {
    this.appConfig = appConfig;
    this.confGetter = confGetter;
    this.cloudLoggingEnabled = appConfig.getBoolean("yb.cloud.enabled");
    this.shellLogsManager = shellLogsManager;
  }

  public ShellResponse run(
      List<String> command, Map<String, String> extraEnvVars, boolean logCmdOutput) {
    return run(command, extraEnvVars, logCmdOutput, null /*description*/);
  }

  public ShellResponse run(
      List<String> command,
      Map<String, String> extraEnvVars,
      boolean logCmdOutput,
      String description) {
    return run(
        command,
        extraEnvVars,
        logCmdOutput,
        description,
        RedactionTarget.QUERY_PARAMS /*shellOutputRedactionTarget*/);
  }

  public ShellResponse run(
      List<String> command,
      Map<String, String> extraEnvVars,
      boolean logCmdOutput,
      String description,
      RedactionTarget shellOutputRedactionTarget) {
    return run(
        command,
        ShellProcessContext.builder()
            .extraEnvVars(extraEnvVars)
            .logCmdOutput(logCmdOutput)
            .description(description)
            .shellOutputRedactionTarget(shellOutputRedactionTarget)
            .build());
  }

  @VisibleForTesting
  static Map<String, String> redactEnvVars(Map<String, String> envVars) {
    Map<String, String> redacted = new HashMap<>(envVars);
    redacted.replaceAll(
        (k, v) ->
            SENSITIVE_ENV_VAR_PAT.matcher(k).matches() ? RedactingService.SECRET_REPLACEMENT : v);
    return redacted;
  }

  /**
   * *
   *
   * @param command - command to run with list of args
   * @param context - command context
   * @return shell response
   */
  public ShellResponse run(List<String> command, ShellProcessContext context) {
    List<String> redactedCommand = context.redactCommand(command);
    ProcessBuilder pb = new ProcessBuilder(command);
    Map<String, String> envVars = pb.environment();
    Map<String, String> extraEnvVars = context.getExtraEnvVars();
    if (MapUtils.isNotEmpty(extraEnvVars)) {
      envVars.putAll(extraEnvVars);
    }
    Duration keepAliveTime =
        confGetter.getGlobalConf(GlobalConfKeys.nodeAgentConnectionKeepAliveTime);
    Duration keepAliveTimeout =
        confGetter.getGlobalConf(GlobalConfKeys.nodeAgentConnectionKeepAliveTimeout);
    Duration describePollDeadline =
        confGetter.getGlobalConf(GlobalConfKeys.nodeAgentDescribePollDeadline);
    int requestLogLevel = confGetter.getGlobalConf(GlobalConfKeys.nodeAgentServerRequestLogLevel);
    String correlationId = MDC.get(LogUtil.CORRELATION_ID);
    if (StringUtils.isEmpty(correlationId)) {
      correlationId = UUID.randomUUID().toString();
      log.debug("Using correlation ID {}", correlationId);
    }
    envVars.put(LogUtil.CORRELATION_ID.replaceAll("-", "_"), correlationId);
    envVars.put(NODE_AGENT_REQUEST_LOG_LEVEL, String.valueOf(requestLogLevel));
    envVars.put(GRPC_KEEPALIVE_TIME_MS_ENV, String.valueOf(keepAliveTime.toMillis()));
    envVars.put(GRPC_KEEPALIVE_TIMEOUT_MS_ENV, String.valueOf(keepAliveTimeout.toMillis()));
    envVars.put(
        NODE_AGENT_DESCRIBE_POLL_DEADLINE_MS_ENV, String.valueOf(describePollDeadline.toMillis()));

    String devopsHome = appConfig.getString("yb.devops.home");
    if (devopsHome != null) {
      pb.directory(new File(devopsHome));
    }

    ShellResponse response = new ShellResponse();
    response.code = ERROR_CODE_GENERIC_ERROR;
    String description =
        context.getDescription() == null
            ? StringUtils.abbreviateMiddle(String.join(" ", redactedCommand), " ... ", 140)
            : context.getDescription();
    response.description = description;

    // Sensitive output is kept in memory, so that no shell_process file holds it, unless that is
    // turned off. Either way this handler logs none of it: a line of it, such as query text, can
    // contain "[app]".
    boolean sensitiveOutput = context.isSensitiveOutput();
    boolean outputInMemory =
        sensitiveOutput
            && confGetter.getGlobalConf(GlobalConfKeys.keepSensitiveShellOutputInMemory);
    File tempOutputFile = null;
    File tempErrorFile = null;
    long startMs = 0;
    Process process = null;
    UUID processUUID = context.getUuid() != null ? context.getUuid() : UUID.randomUUID();
    try {
      if (!outputInMemory) {
        Pair<File, File> logFiles = shellLogsManager.createFilesForProcess(processUUID);
        tempOutputFile = logFiles.getLeft();
        tempErrorFile = logFiles.getRight();
        pb.redirectOutput(tempOutputFile);
        pb.redirectError(tempErrorFile);
      }
      startMs = System.currentTimeMillis();
      String logMsg = String.format("Starting proc (abbrev cmd) - %s", response.description);
      if (context.isTraceLogging()) {
        log.trace(logMsg);
      } else {
        log.info(logMsg);
      }
      String fullCommand = "'" + String.join("' '", redactedCommand) + "'";
      if (appConfig.getBoolean("yb.log.logEnvVars") && extraEnvVars != null) {
        fullCommand =
            Joiner.on(" ").withKeyValueSeparator("=").join(redactEnvVars(extraEnvVars))
                + fullCommand;
      }
      logMsg =
          outputInMemory
              ? String.format("Starting proc (full cmd) - %s - output kept in memory", fullCommand)
              : String.format(
                  "Starting proc (full cmd) - %s - logging stdout=%s, stderr=%s",
                  fullCommand, tempOutputFile.getAbsolutePath(), tempErrorFile.getAbsolutePath());
      if (context.isTraceLogging()) {
        log.trace(logMsg);
      } else {
        log.info(logMsg);
      }

      long endTimeMs = 0;
      if (context.getTimeoutSecs() > 0) {
        endTimeMs = System.currentTimeMillis() + context.getTimeoutSecs() * 1000;
      }
      process = pb.start();
      if (context.getUuid() != null) {
        Util.setPID(context.getUuid(), process);
      }
      // We only read the last yb.logs.max_msg_size of stderr.
      // stdout has `data` so we wont limit that.
      OutputCollector outputCollector = null;
      OutputCollector errorCollector = null;
      boolean timedOut;
      if (outputInMemory) {
        outputCollector = new OutputCollector(process.getInputStream(), Long.MAX_VALUE);
        errorCollector = new OutputCollector(process.getErrorStream(), getMaxLogMsgSize());
        timedOut =
            waitForProcessExit(process, description, outputCollector, errorCollector, endTimeMs);
      } else {
        timedOut =
            waitForProcessExit(
                process, description, tempOutputFile, tempErrorFile, !sensitiveOutput, endTimeMs);
      }
      boolean logCmdOutput = context.isLogCmdOutput() && !sensitiveOutput;
      try (BufferedReader outputStream =
              outputInMemory
                  ? outputCollector.getReader()
                  : getLastNReader(tempOutputFile, Long.MAX_VALUE);
          BufferedReader errorStream =
              outputInMemory
                  ? errorCollector.getReader()
                  : getLastNReader(tempErrorFile, getMaxLogMsgSize())) {
        if (logCmdOutput) {
          log.debug("Proc stdout for '{}' :", response.description);
        }
        String processOutput =
            getOutputLines(outputStream, logCmdOutput, context.getShellOutputRedactionTarget());
        String processError =
            getOutputLines(errorStream, logCmdOutput, context.getShellOutputRedactionTarget());
        try {
          response.code = process.exitValue();
        } catch (IllegalThreadStateException itse) {
          response.code = ERROR_CODE_GENERIC_ERROR;
          log.warn(
              "Expected process to be shut down, marking this process as failed '{}'",
              response.description,
              itse);
        }
        response.message = (response.code == ERROR_CODE_SUCCESS) ? processOutput : processError;
        String specificErrMsg = getPythonErrMsg(response.code, processOutput);
        if (specificErrMsg != null) {
          String ansibleErrMsg = getAnsibleErrMsg(response.code, specificErrMsg, processError);
          if (ansibleErrMsg != null) {
            specificErrMsg = ansibleErrMsg;
          }
          response.message = specificErrMsg;
        }
        if (timedOut) {
          // The process was SIGKILLed, so its exit code carries no information about why it was
          // stuck. Say so explicitly, otherwise the task fails with an opaque signal code.
          response.code = ERROR_CODE_GENERIC_ERROR;
          response.message =
              String.format(
                  "Command timed out after %d seconds and was aborted. Output: %s",
                  context.getTimeoutSecs(),
                  StringUtils.isBlank(processError) ? processOutput : processError);
        }
      }
    } catch (IOException | InterruptedException e) {
      response.code = ERROR_CODE_GENERIC_ERROR;
      if (e instanceof InterruptedException) {
        response.code = ERROR_CODE_EXECUTION_CANCELLED;
      }
      log.error("Exception running command '{}'", response.description, e);
      response.message = e.getMessage();
      // Send a kill signal to ensure process is cleaned up in case of any failure.
      if (process != null && process.isAlive()) {
        // Gracefully terminate (SIGTERM) the process and its descendants.
        destroy(process);
        try {
          process.waitFor(DESTROY_GRACE_TIMEOUT.getSeconds(), TimeUnit.SECONDS);
        } catch (InterruptedException e1) {
          log.error(
              "Process could not be destroyed gracefully within the specified time '{}'",
              response.description);
          destroyForcibly(process, response.description);
        }
      }
    } finally {
      if (startMs > 0) {
        response.durationMs = System.currentTimeMillis() - startMs;
      }
      String status =
          (ERROR_CODE_SUCCESS == response.code) ? "success" : ("failure code=" + response.code);
      String logMsg =
          String.format(
              "Completed proc '%s' status=%s [ %d ms ]",
              response.description, status, response.durationMs);
      if (context.isTraceLogging()) {
        log.trace(logMsg);
      } else {
        log.info(logMsg);
      }
      shellLogsManager.onProcessStop(processUUID);
      if (context.getUuid() != null) {
        // TODO revisit this leak fix for backup for a cleaner approach.
        Util.removeProcess(context.getUuid());
      }
    }
    return response;
  }

  private String getOutputLines(BufferedReader reader, boolean logOutput, RedactionTarget target) {
    Marker fileMarker = MarkerFactory.getMarker("fileOnly");
    Marker consoleMarker = MarkerFactory.getMarker("consoleOnly");
    String lines = reader.lines().collect(Collectors.joining("\n"));
    if (logOutput) {
      // Redacted as a whole, not line by line: a YAML value can continue on lines below its key.
      String redacted = RedactingService.redactShellProcessOutput(lines, target);
      redacted.lines().forEach(line -> log.debug(fileMarker, line));
      if (cloudLoggingEnabled && !redacted.isBlank()) {
        log.debug(consoleMarker, redacted.trim());
      }
    }
    return lines.trim();
  }

  private long getMaxLogMsgSize() {
    return appConfig.getBytes(YB_LOGS_MAX_MSG_SIZE);
  }

  /** For a given file return a bufferred reader that reads only last N bytes. */
  private static BufferedReader getLastNReader(File file, long lastNBytes)
      throws FileNotFoundException {
    final BufferedReader reader =
        new BufferedReader(new InputStreamReader(new FileInputStream(file)));
    long skip = file.length() - lastNBytes;
    if (skip > 0) {
      try {
        log.warn("Skipped first {} bytes because max_msg_size= {}", reader.skip(skip), lastNBytes);
      } catch (IOException e) {
        log.warn("Unexpected exception when skipping large file", e);
      }
    }
    return reader;
  }

  public ShellResponse run(List<String> command, Map<String, String> extraEnvVars) {
    return run(command, extraEnvVars, true /*logCommandOutput*/);
  }

  public ShellResponse run(List<String> command, Map<String, String> extraEnvVars, UUID uuid) {
    return run(
        command,
        ShellProcessContext.builder()
            .extraEnvVars(extraEnvVars)
            .logCmdOutput(true)
            .uuid(uuid)
            .build());
  }

  public ShellResponse run(
      List<String> command, Map<String, String> extraEnvVars, String description) {
    return run(command, extraEnvVars, true /*logCommandOutput*/, description);
  }

  public ShellResponse run(
      List<String> command,
      Map<String, String> extraEnvVars,
      String description,
      Map<String, String> sensitiveData) {
    return run(
        command,
        ShellProcessContext.builder()
            .extraEnvVars(extraEnvVars)
            .logCmdOutput(true)
            .description(description)
            .sensitiveData(sensitiveData)
            .build());
  }

  // This method is copied mostly from Process.waitFor(long, TimeUnit) to make poll interval longer
  // than the default 100ms.
  private static boolean waitFor(Process process, Duration timeout, Duration pollInterval)
      throws InterruptedException {
    long remMs = timeout.toMillis();
    long timeoutMs = timeout.toMillis();
    long pollIntervalMs = pollInterval.toMillis();
    long startTime = System.currentTimeMillis();

    while (true) {
      try {
        process.exitValue();
        return true;
      } catch (IllegalThreadStateException e) {
        if (remMs < 0) {
          // A last call to exitValue() has been made once before exiting.
          break;
        }
      }
      remMs = timeoutMs - (System.currentTimeMillis() - startTime);
      if (remMs > 0) {
        Thread.sleep(Math.min(remMs + 1, pollIntervalMs));
      }
    }
    return false;
  }

  // Returns true if the process was aborted because it exceeded endTimeMs, false if it exited on
  // its own.
  private static boolean waitForProcessExit(
      Process process,
      String description,
      File outFile,
      File errFile,
      boolean logAppLines,
      long endTimeMs)
      throws IOException, InterruptedException {
    boolean timedOut = false;
    try (FileInputStream outputInputStream = new FileInputStream(outFile);
        InputStreamReader outputReader = new InputStreamReader(outputInputStream);
        FileInputStream errInputStream = new FileInputStream(errFile);
        InputStreamReader errReader = new InputStreamReader(errInputStream);
        BufferedReader outputStream = new BufferedReader(outputReader);
        BufferedReader errorStream = new BufferedReader(errReader)) {
      while (!waitFor(process, Duration.ofSeconds(1), Duration.ofMillis(500))) {
        // read a limited number of lines so that we don't
        // get stuck infinitely without getting to the time check
        tailStream(outputStream, 10000 /*maxLines*/, logAppLines);
        tailStream(errorStream, 10000 /*maxLines*/, logAppLines);
        if (endTimeMs > 0 && (System.currentTimeMillis() >= endTimeMs)) {
          log.warn("Aborting command {} forcibly because it took too long", description);
          timedOut = true;
          destroyForcibly(process, description);
          break;
        }
      }
      // check for any remaining lines
      tailStream(outputStream, logAppLines);
      tailStream(errorStream, logAppLines);
    }
    return timedOut;
  }

  // Same as above for output kept in memory, which is read as it is written so that the process
  // doesn't block on a full pipe. Its "[app]" lines are not logged.
  private static boolean waitForProcessExit(
      Process process,
      String description,
      OutputCollector outCollector,
      OutputCollector errCollector,
      long endTimeMs)
      throws IOException, InterruptedException {
    long pollMs = MIN_OUTPUT_POLL_MS;
    while (true) {
      boolean read = outCollector.readAvailable() | errCollector.readAvailable();
      if (!process.isAlive()) {
        readRest(outCollector, errCollector);
        return false;
      }
      if (endTimeMs > 0 && System.currentTimeMillis() >= endTimeMs) {
        log.warn("Aborting command {} forcibly because it took too long", description);
        destroyForcibly(process, description, true /* keepPipes */);
        readRest(outCollector, errCollector);
        return true;
      }
      if (read) {
        pollMs = MIN_OUTPUT_POLL_MS;
      } else {
        process.waitFor(pollMs, TimeUnit.MILLISECONDS);
        pollMs = Math.min(pollMs * 2, MAX_OUTPUT_POLL_MS);
      }
    }
  }

  // Called once the process has exited. All it wrote is in the pipes now, or in the copy of them
  // the JDK keeps when it closes them, so reading what is available gets all of it. Nothing waits
  // for the pipes to close: until the JDK closes them, a process that outlived the command can hold
  // them open. Once the JDK has closed them, what is left is that copy, so this ends.
  private static void readRest(OutputCollector outCollector, OutputCollector errCollector)
      throws IOException {
    while (outCollector.readAvailable() | errCollector.readAvailable()) {}
  }

  private static void tailStream(BufferedReader br, boolean logAppLines) throws IOException {
    tailStream(br, 0 /*maxLines*/, logAppLines);
  }

  private static void tailStream(BufferedReader br, long maxLines, boolean logAppLines)
      throws IOException {

    String line;
    long count = 0;
    // Note: technically, this readLine can pick up incomplete lines as we race
    // with the process output being appended to this file but for the purposes
    // of logging, it is ok to log partial lines.
    while ((line = br.readLine()) != null) {
      line = line.trim();
      if (logAppLines && line.contains("[app]")) {
        log.info(line);
      }
      count++;
      if (maxLines > 0 && count >= maxLines) {
        return;
      }
    }
  }

  // Gracefully terminate (SIGTERM) the process and its descendants (e.g. the grep/awk/zcat
  // stages of a shell pipeline). Descendants are signalled before the parent so they are not
  // reparented to init before they receive the signal.
  private static void destroy(Process process) {
    process.descendants().forEach(ProcessHandle::destroy);
    process.destroy();
  }

  private static void destroyForcibly(Process process, String description) {
    destroyForcibly(process, description, false /* keepPipes */);
  }

  // keepPipes kills the process through its handle, which leaves its stdout and stderr pipes open
  // so that what it wrote before it was killed can still be read; Process.destroyForcibly closes
  // them.
  private static void destroyForcibly(Process process, String description, boolean keepPipes) {
    // Kill the descendants (e.g. the grep/awk/zcat stages of a shell pipeline) before the
    // parent.
    process.descendants().forEach(ProcessHandle::destroyForcibly);
    if (keepPipes) {
      process.toHandle().destroyForcibly();
    } else {
      process.destroyForcibly();
    }
    try {
      process.waitFor(DESTROY_GRACE_TIMEOUT.getSeconds(), TimeUnit.SECONDS);
      log.info("Process was succesfully forcibly terminated '{}'", description);
    } catch (InterruptedException ie) {
      log.warn("Ignoring problem with forcible process termination '{}'", description, ie);
    }
  }

  private static String getAnsibleErrMsg(int code, String pythonErrMsg, String stderr) {

    if (pythonErrMsg == null || stderr == null || code == ERROR_CODE_SUCCESS) return null;

    String result = null;

    Matcher ansibleFailMatch = ANSIBLE_FAIL_PAT.matcher(pythonErrMsg);
    if (ansibleFailMatch.find()) {
      result = ansibleFailMatch.group(1) + ansibleFailMatch.group(2);

      // By default, python logging module writes to stderr.
      // Attempt to find a line in ansible stderr for the failed task.
      // Logs for each task are separated by empty lines.
      // Some fatal failures are ignored by ansible, so skip them.
      for (String s : stderr.split("\\R\\R")) {
        if (s.contains(ANSIBLE_IGNORING)) {
          continue;
        }
        Matcher m = ANSIBLE_FAILED_TASK_PAT.matcher(s);
        if (m.find()) {
          result += "\n" + m.group(0);
        }
      }
    }
    return result;
  }

  /**
   * Collects a process's stdout or stderr in memory, keeping only the last maxBytes, as
   * getLastNReader does for files. It reads only what the stream has available, so that a read
   * never blocks.
   */
  @VisibleForTesting
  static class OutputCollector {
    private final InputStream stream;
    private final long maxBytes;
    private final byte[] buffer = new byte[65536];
    // Kept as the chunks read, so that the output, which can be many MB, is never copied to grow
    // a buffer, and the start of it is dropped a chunk at a time.
    private final Deque<byte[]> chunks = new ArrayDeque<>();
    private long size;
    private long skippedBytes;

    OutputCollector(InputStream stream, long maxBytes) {
      this.stream = stream;
      this.maxBytes = maxBytes;
    }

    /**
     * Reads at most one buffer of what is available, so that a process that keeps the pipe full
     * doesn't keep the caller from its timeout check. Returns whether anything was read.
     */
    boolean readAvailable() throws IOException {
      int available = stream.available();
      if (available <= 0) {
        return false;
      }
      int n = stream.read(buffer, 0, Math.min(available, buffer.length));
      if (n <= 0) {
        return false;
      }
      append(Arrays.copyOf(buffer, n));
      return true;
    }

    private void append(byte[] chunk) {
      chunks.addLast(chunk);
      size += chunk.length;
      while (chunks.size() > 1 && size - chunks.getFirst().length >= maxBytes) {
        byte[] dropped = chunks.removeFirst();
        size -= dropped.length;
        skippedBytes += dropped.length;
      }
    }

    /** Called once the process has exited and its output has been read. Closes the stream. */
    BufferedReader getReader() throws IOException {
      stream.close();
      long skip = Math.max(0, size - maxBytes);
      if (skippedBytes + skip > 0) {
        log.warn("Skipped first {} bytes because max_msg_size= {}", skippedBytes + skip, maxBytes);
      }
      // Each chunk is released once the reader has moved past it, so that the chunks are not all
      // held next to the String the caller builds from them.
      Enumeration<InputStream> rest =
          new Enumeration<>() {
            @Override
            public boolean hasMoreElements() {
              return !chunks.isEmpty();
            }

            @Override
            public InputStream nextElement() {
              return new ByteArrayInputStream(chunks.removeFirst());
            }
          };
      InputStream in = new SequenceInputStream(rest);
      in.skipNBytes(skip);
      return new BufferedReader(new InputStreamReader(in));
    }
  }

  @VisibleForTesting
  static String getPythonErrMsg(int code, String stdout) {
    if (stdout == null || code == ERROR_CODE_SUCCESS) return null;

    try {
      Matcher matcher = PYTHON_ERROR_PAT.matcher(stdout);
      if (matcher.find()) {
        Map<String, String> values =
            Json.mapper()
                .readValue(matcher.group(2).trim(), new TypeReference<Map<String, String>>() {});
        return values.get("type") + ": " + values.get("message");
      }
    } catch (Exception e) {
      log.error("Error occurred in processing command output", e);
    }
    return null;
  }
}
