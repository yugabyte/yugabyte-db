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
import com.google.common.util.concurrent.ThreadFactoryBuilder;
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
import java.util.ArrayList;
import java.util.Arrays;
import java.util.Collections;
import java.util.Deque;
import java.util.HashMap;
import java.util.List;
import java.util.Map;
import java.util.UUID;
import java.util.concurrent.ExecutionException;
import java.util.concurrent.ExecutorService;
import java.util.concurrent.Future;
import java.util.concurrent.RejectedExecutionException;
import java.util.concurrent.SynchronousQueue;
import java.util.concurrent.TimeUnit;
import java.util.concurrent.TimeoutException;
import java.util.regex.Matcher;
import java.util.regex.Pattern;
import java.util.stream.Collectors;
import javax.annotation.Nullable;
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
  // How long, in total, to wait for the output that is kept in memory once the process has exited.
  @VisibleForTesting static Duration OUTPUT_READ_TIMEOUT = Duration.ofSeconds(10);

  private final Config appConfig;
  private final RuntimeConfGetter confGetter;
  private final boolean cloudLoggingEnabled;
  private final ShellLogsManager shellLogsManager;
  // Reads the output that is kept in memory, a thread per stream. It has no bound and no queue: a
  // reader that had to wait for a thread would leave its process blocked on a full pipe. A read
  // can't be interrupted, so a reader whose pipe is held open by a process that outlived the
  // command keeps its thread until that process writes or exits. Once the command has exited, the
  // JDK closes the pipe after that read returns, so a later write by that process fails.
  private final ExecutorService outputReaders;

  static final Pattern PYTHON_ERROR_PAT =
      Pattern.compile("(<yb-python-error>)(.*?)(</yb-python-error>)", Pattern.DOTALL);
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
      Config appConfig,
      RuntimeConfGetter confGetter,
      ShellLogsManager shellLogsManager,
      PlatformExecutorFactory executorFactory) {
    this.appConfig = appConfig;
    this.confGetter = confGetter;
    this.cloudLoggingEnabled = appConfig.getBoolean("yb.cloud.enabled");
    this.shellLogsManager = shellLogsManager;
    this.outputReaders =
        executorFactory.createExecutor(
            "shell_output_readers",
            0 /* corePoolSize */,
            Integer.MAX_VALUE /* maxPoolSize */,
            Duration.ofMinutes(1) /* keepAliveTime */,
            new SynchronousQueue<>(),
            new ThreadFactoryBuilder()
                .setNameFormat("shell-output-reader-%d")
                .setDaemon(true)
                .build());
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

    // Sensitive output is kept in memory, so that no shell_process file holds it.
    boolean outputInMemory = context.isSensitiveOutput();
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
      if (outputInMemory) {
        try {
          outputCollector =
              new OutputCollector(outputReaders, process.getInputStream(), Long.MAX_VALUE);
          errorCollector =
              new OutputCollector(outputReaders, process.getErrorStream(), getMaxLogMsgSize());
        } catch (RejectedExecutionException e) {
          // The pool is shut down with YBA. As an IOException, the catch below kills the process.
          throw new IOException("No thread to read the output of '" + description + "'", e);
        }
      }
      boolean timedOut =
          waitForProcessExit(process, description, tempOutputFile, tempErrorFile, endTimeMs);
      long readDeadlineMs = System.currentTimeMillis() + OUTPUT_READ_TIMEOUT.toMillis();
      boolean logCmdOutput = context.isLogCmdOutput();
      try (BufferedReader outputStream =
              outputInMemory
                  ? outputCollector.getReader(description, readDeadlineMs, timedOut)
                  : getLastNReader(tempOutputFile, Long.MAX_VALUE);
          BufferedReader errorStream =
              outputInMemory
                  ? errorCollector.getReader(description, readDeadlineMs, timedOut)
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
  // its own. The files are null when the output is kept in memory: its "[app]" lines are not
  // logged, as a line of it, such as query text, can contain "[app]".
  private static boolean waitForProcessExit(
      Process process,
      String description,
      @Nullable File outFile,
      @Nullable File errFile,
      long endTimeMs)
      throws IOException, InterruptedException {
    boolean timedOut = false;
    try (BufferedReader outputStream = openReader(outFile);
        BufferedReader errorStream = openReader(errFile)) {
      while (!waitFor(process, Duration.ofSeconds(1), Duration.ofMillis(500))) {
        // read a limited number of lines so that we don't
        // get stuck infinitely without getting to the time check
        tailStream(outputStream, 10000 /*maxLines*/);
        tailStream(errorStream, 10000 /*maxLines*/);
        if (endTimeMs > 0 && (System.currentTimeMillis() >= endTimeMs)) {
          log.warn("Aborting command {} forcibly because it took too long", description);
          timedOut = true;
          destroyForcibly(process, description);
          break;
        }
      }
      // check for any remaining lines
      tailStream(outputStream);
      tailStream(errorStream);
    }
    return timedOut;
  }

  @Nullable
  private static BufferedReader openReader(@Nullable File file) throws FileNotFoundException {
    return file == null
        ? null
        : new BufferedReader(new InputStreamReader(new FileInputStream(file)));
  }

  private static void tailStream(@Nullable BufferedReader br) throws IOException {
    tailStream(br, 0 /*maxLines*/);
  }

  private static void tailStream(@Nullable BufferedReader br, long maxLines) throws IOException {
    if (br == null) {
      return;
    }
    String line;
    long count = 0;
    // Note: technically, this readLine can pick up incomplete lines as we race
    // with the process output being appended to this file but for the purposes
    // of logging, it is ok to log partial lines.
    while ((line = br.readLine()) != null) {
      line = line.trim();
      if (line.contains("[app]")) {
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
    // Kill the descendants (e.g. the grep/awk/zcat stages of a shell pipeline) before the
    // parent.
    process.descendants().forEach(ProcessHandle::destroyForcibly);
    process.destroyForcibly();
    try {
      process.waitFor(DESTROY_GRACE_TIMEOUT.getSeconds(), TimeUnit.SECONDS);
      log.info("Process was succesfully forcibly terminated '{}'", description);
    } catch (InterruptedException ie) {
      log.warn("Ignoring problem with forcible process termination '{}'", description, ie);
    }
  }

  /**
   * Reads a process's stdout or stderr into memory on its own thread, so that the process never
   * blocks on a full pipe. Keeps only the last maxBytes, as getLastNReader does for files.
   */
  @VisibleForTesting
  static class OutputCollector {
    // Kept as the chunks read, so that the output, which can be many MB, is never copied to grow
    // a buffer, and the start of it is dropped a chunk at a time.
    private final Deque<byte[]> chunks = new ArrayDeque<>();
    private final long maxBytes;
    private final Future<?> readDone;
    private long size;
    private long skippedBytes;
    // Set once getReader has returned: what is read after that is discarded, so that it doesn't
    // grow the buffer.
    private boolean done;

    OutputCollector(ExecutorService readers, InputStream stream, long maxBytes) {
      this.maxBytes = maxBytes;
      this.readDone =
          readers.submit(
              () -> {
                try (stream) {
                  byte[] buffer = new byte[65536];
                  int n;
                  while ((n = stream.read(buffer)) != -1) {
                    append(Arrays.copyOf(buffer, n));
                  }
                }
                return null;
              });
    }

    @VisibleForTesting
    synchronized long bufferedBytes() {
      return size;
    }

    private synchronized void append(byte[] chunk) {
      if (done) {
        return;
      }
      chunks.addLast(chunk);
      size += chunk.length;
      while (chunks.size() > 1 && size - chunks.getFirst().length >= maxBytes) {
        byte[] dropped = chunks.removeFirst();
        size -= dropped.length;
        skippedBytes += dropped.length;
      }
    }

    /**
     * Called once the process has exited. A process that outlived the command and is no longer its
     * descendant, such as one started in the background by a subshell that has exited, can still
     * hold the stream open, so this waits only until deadlineMs, shared by stdout and stderr, and
     * then returns what was read.
     *
     * @param destroyed the process was killed, which closes its streams, so a failed read is
     *     expected and what was read is returned. Otherwise a failed read fails the command, as a
     *     failed read of an output file does.
     */
    BufferedReader getReader(String description, long deadlineMs, boolean destroyed)
        throws InterruptedException, IOException {
      try {
        readDone.get(Math.max(0, deadlineMs - System.currentTimeMillis()), TimeUnit.MILLISECONDS);
      } catch (TimeoutException e) {
        log.warn(
            "Output of '{}' was still open {} after the process exited, using what was read",
            description,
            OUTPUT_READ_TIMEOUT);
      } catch (ExecutionException e) {
        if (!destroyed) {
          throw new IOException("Failed to read the output of '" + description + "'", e.getCause());
        }
        log.warn("Failed to read the output of killed '{}'", description, e.getCause());
      }
      List<InputStream> streams = new ArrayList<>();
      long skip;
      synchronized (this) {
        done = true;
        chunks.forEach(chunk -> streams.add(new ByteArrayInputStream(chunk)));
        skip = Math.max(0, size - maxBytes);
        if (skippedBytes + skip > 0) {
          log.warn(
              "Skipped first {} bytes because max_msg_size= {}", skippedBytes + skip, maxBytes);
        }
        // The returned reader holds the chunks now.
        chunks.clear();
        size = 0;
      }
      InputStream in = new SequenceInputStream(Collections.enumeration(streams));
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
