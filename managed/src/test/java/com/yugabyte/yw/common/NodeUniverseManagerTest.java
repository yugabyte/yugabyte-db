// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.common;

import static org.junit.Assert.assertEquals;
import static org.junit.Assert.assertFalse;
import static org.junit.Assert.assertTrue;
import static org.mockito.ArgumentMatchers.any;
import static org.mockito.ArgumentMatchers.anyList;
import static org.mockito.ArgumentMatchers.eq;
import static org.mockito.Mockito.times;
import static org.mockito.Mockito.verify;
import static org.mockito.Mockito.when;

import com.yugabyte.yw.commissioner.NodeAgentPoller;
import com.yugabyte.yw.common.config.GlobalConfKeys;
import com.yugabyte.yw.common.config.ProviderConfKeys;
import com.yugabyte.yw.common.config.RuntimeConfGetter;
import com.yugabyte.yw.models.AccessKey;
import com.yugabyte.yw.models.Provider;
import com.yugabyte.yw.models.Universe;
import com.yugabyte.yw.models.helpers.NodeDetails;
import java.nio.charset.StandardCharsets;
import java.time.Duration;
import java.util.List;
import java.util.Optional;
import java.util.concurrent.TimeUnit;
import org.junit.Before;
import org.junit.Test;
import org.junit.runner.RunWith;
import org.mockito.ArgumentCaptor;
import org.mockito.InjectMocks;
import org.mockito.Mock;
import org.mockito.junit.MockitoJUnitRunner;

@RunWith(MockitoJUnitRunner.Silent.class)
public class NodeUniverseManagerTest extends FakeDBApplication {

  @InjectMocks NodeUniverseManager nodeUniverseManager;

  @Mock ShellProcessHandler shellProcessHandler;
  @Mock RuntimeConfGetter mockConfGetter;
  @Mock LocalNodeUniverseManager localNodeUniverseManager;
  @Mock NodeActionRunner nodeActionRunner;
  @Mock ImageBundleUtil imageBundleUtil;
  @Mock NodeAgentPoller nodeAgentPoller;
  @Mock NodeAgentClient nodeAgentClient;
  @Mock FileHelperService fileHelperService;

  private Provider defaultProvider;
  private ArgumentCaptor<List<String>> commandCaptor;
  private ArgumentCaptor<ShellProcessContext> shellProcessContextCaptor;

  @Before
  public void setUp() {
    defaultProvider = ModelFactory.awsProvider(ModelFactory.testCustomer());
    AccessKey.create(defaultProvider.getUuid(), "akc", new AccessKey.KeyInfo());
    commandCaptor = ArgumentCaptor.forClass(List.class);
    shellProcessContextCaptor = ArgumentCaptor.forClass(ShellProcessContext.class);
    when(nodeAgentClient.maybeGetAndUpgrade(any())).thenReturn(Optional.empty());
    when(mockConfGetter.getGlobalConf(eq(GlobalConfKeys.ssh2Enabled))).thenReturn(false);
    when(mockConfGetter.getGlobalConf(eq(GlobalConfKeys.devopsCommandTimeout)))
        .thenReturn(Duration.ofHours(1));
    when(mockConfGetter.getConfForScope(
            any(Provider.class), eq(ProviderConfKeys.remoteTmpDirectory)))
        .thenReturn("/tmp");
  }

  @Test
  public void testRunYsqlBatchCommandsDisablesCommandLogging() {
    Universe universe =
        ModelFactory.createFromConfig(defaultProvider, "slow-query-test", "r1-az1-1-1");
    NodeDetails node = universe.getUniverseDetails().nodeDetailsSet.iterator().next();
    String sensitiveQuery = "SELECT query, calls FROM pg_stat_statements WHERE query LIKE '%ssn%'";

    when(shellProcessHandler.run(anyList(), any(ShellProcessContext.class)))
        .thenReturn(ShellResponse.create(0, "ok"));

    nodeUniverseManager.runYsqlBatchCommands(
        node, universe, "postgres", List.of(sensitiveQuery), 180L, false, false, false);

    verify(shellProcessHandler).run(commandCaptor.capture(), shellProcessContextCaptor.capture());
    ShellProcessContext context = shellProcessContextCaptor.getValue();
    assertFalse(context.isLogCmdOutput());
    assertTrue(context.isSensitiveOutput());
    assertTrue(context.getRedactedVals().containsValue(Util.REDACTED_YSQL_QUERY));
    assertTrue(
        context.getRedactedVals().keySet().stream()
            .anyMatch(val -> val.contains("pg_stat_statements")));
  }

  @Test
  public void testRunYsqlBatchCommandsLogsCommandByDefault() {
    Universe universe =
        ModelFactory.createFromConfig(defaultProvider, "slow-query-test-2", "r1-az1-1-1");
    NodeDetails node = universe.getUniverseDetails().nodeDetailsSet.iterator().next();
    String query = "SELECT 1";

    when(shellProcessHandler.run(anyList(), any(ShellProcessContext.class)))
        .thenReturn(ShellResponse.create(0, "ok"));

    nodeUniverseManager.runYsqlBatchCommands(
        node, universe, "postgres", List.of(query), 180L, false, false, true);

    verify(shellProcessHandler).run(commandCaptor.capture(), shellProcessContextCaptor.capture());
    ShellProcessContext context = shellProcessContextCaptor.getValue();
    assertTrue(context.isLogCmdOutput());
    assertFalse(context.isSensitiveOutput());
    assertTrue(context.getRedactedVals().isEmpty());
  }

  @Test
  public void testRunYsqlBatchCommandsWithPasswordIsNotSensitiveOutput() {
    Universe universe =
        ModelFactory.createFromConfig(defaultProvider, "slow-query-test-3", "r1-az1-1-1");
    NodeDetails node = universe.getUniverseDetails().nodeDetailsSet.iterator().next();

    when(shellProcessHandler.run(anyList(), any(ShellProcessContext.class)))
        .thenReturn(ShellResponse.create(0, "ok"));

    nodeUniverseManager.runYsqlBatchCommands(
        node, universe, "postgres", List.of("ALTER USER u PASSWORD 'p'"), 180L, false, false, true);

    verify(shellProcessHandler).run(commandCaptor.capture(), shellProcessContextCaptor.capture());
    ShellProcessContext context = shellProcessContextCaptor.getValue();
    assertFalse(context.isLogCmdOutput());
    assertFalse(context.isSensitiveOutput());
  }

  @Test
  public void testGetYsqlSocketDirExpressionMatchesPort() {
    assertEquals(
        "$(dirname \"$(ls -t /tmp/.yb.*/.s.PGSQL.6970 2>/dev/null | head -1)\")",
        NodeUniverseManager.getYsqlSocketDirExpression("/tmp", "6970"));
    // Postgres falls back to /tmp when tmp_dir is too long.
    assertEquals(
        "$(dirname \"$(ls -t /home/yugabyte/tmp/.yb.*/.s.PGSQL.6970"
            + " /tmp/.yb.*/.s.PGSQL.6970 2>/dev/null | head -1)\")",
        NodeUniverseManager.getYsqlSocketDirExpression("/home/yugabyte/tmp", "6970"));
  }

  @Test
  public void testRunYsqlBatchCommandsPicksSocketForConnectedPort() {
    Universe universe =
        ModelFactory.createFromConfig(defaultProvider, "socket-port-test", "r1-az1-1-1");
    NodeDetails node = universe.getUniverseDetails().nodeDetailsSet.iterator().next();
    node.ysqlServerRpcPort = 6969;
    node.internalYsqlServerRpcPort = 6970;

    when(shellProcessHandler.run(anyList(), any(ShellProcessContext.class)))
        .thenReturn(ShellResponse.create(0, "ok"));

    // With connection pooling, postgres listens on the internal port.
    nodeUniverseManager.runYsqlBatchCommands(
        node, universe, "postgres", List.of("SELECT 1"), 180L, true, true);
    nodeUniverseManager.runYsqlBatchCommands(
        node, universe, "postgres", List.of("SELECT 1"), 180L, true, false);

    verify(shellProcessHandler, times(2))
        .run(commandCaptor.capture(), any(ShellProcessContext.class));
    String cpCommand = String.join(" ", commandCaptor.getAllValues().get(0));
    assertTrue(cpCommand, cpCommand.contains("/tmp/.yb.*/.s.PGSQL.6970 2>/dev/null"));
    assertTrue(cpCommand, cpCommand.contains(" -p 6970 "));
    String command = String.join(" ", commandCaptor.getAllValues().get(1));
    assertTrue(command, command.contains("/tmp/.yb.*/.s.PGSQL.6969 2>/dev/null"));
    assertTrue(command, command.contains(" -p 6969 "));
    assertFalse(command, command.contains(".s.PGSQL.*"));
  }

  // An INSERT into slow_queries_data, with characters bash treats specially inside double quotes.
  private static final String SHELL_SPECIAL_QUERY =
      "INSERT INTO t VALUES (E'x\\\\''); SELECT 1; --', E'$$ $HOME \"q\" `echo hi` \\\\n')";

  @Test
  public void testEscapeYsqlQueryForShellReachesYsqlshUnchanged() throws Exception {
    // On Kubernetes, bash on the node parses the -c "..." wrapper directly.
    String escaped = NodeUniverseManager.escapeYsqlQueryForShell(SHELL_SPECIAL_QUERY);
    assertEquals(SHELL_SPECIAL_QUERY, runBash("printf %s \"" + escaped + "\""));
  }

  @Test
  public void testRunYsqlBatchCommandsQueryReachesYsqlshUnchanged() throws Exception {
    Universe universe =
        ModelFactory.createFromConfig(defaultProvider, "shell-escape-test", "r1-az1-1-1");
    NodeDetails node = universe.getUniverseDetails().nodeDetailsSet.iterator().next();

    when(shellProcessHandler.run(anyList(), any(ShellProcessContext.class)))
        .thenReturn(ShellResponse.create(0, "ok"));

    nodeUniverseManager.runYsqlBatchCommands(
        node, universe, "postgres", List.of(SHELL_SPECIAL_QUERY), 180L, false, false);

    verify(shellProcessHandler).run(commandCaptor.capture(), any(ShellProcessContext.class));
    String bashCommand =
        commandCaptor.getValue().stream()
            .filter(part -> part != null && part.contains("/tserver/bin/ysqlsh"))
            .findFirst()
            .orElseThrow();
    String queryArg = bashCommand.substring(bashCommand.indexOf(" -c \"") + 4);
    // ssh.py and node agent wrap an argument holding a space in single quotes for the node's shell.
    assertEquals(SHELL_SPECIAL_QUERY, runBash("bash -c 'printf %s " + queryArg + "'"));
  }

  private static String runBash(String script) throws Exception {
    Process process = new ProcessBuilder("bash", "-c", script).start();
    String out = new String(process.getInputStream().readAllBytes(), StandardCharsets.UTF_8);
    assertTrue(process.waitFor(30, TimeUnit.SECONDS));
    assertEquals(0, process.exitValue());
    return out;
  }
}
