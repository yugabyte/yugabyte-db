package com.yugabyte.yw.common;

import static com.yugabyte.yw.common.TestHelper.testDatabase;
import static org.junit.Assert.assertEquals;
import static org.junit.Assert.assertThrows;
import static org.junit.Assert.assertTrue;
import static org.mockito.ArgumentMatchers.any;
import static org.mockito.ArgumentMatchers.anyBoolean;
import static org.mockito.ArgumentMatchers.anyLong;
import static org.mockito.ArgumentMatchers.anyString;
import static org.mockito.ArgumentMatchers.eq;
import static org.mockito.Mockito.atLeastOnce;
import static org.mockito.Mockito.mock;
import static org.mockito.Mockito.spy;
import static org.mockito.Mockito.verify;
import static org.mockito.Mockito.when;
import static play.inject.Bindings.bind;

import ch.qos.logback.classic.Level;
import ch.qos.logback.classic.Logger;
import ch.qos.logback.classic.spi.ILoggingEvent;
import ch.qos.logback.core.read.ListAppender;
import com.fasterxml.jackson.databind.JsonNode;
import com.google.common.collect.ImmutableList;
import com.typesafe.config.Config;
import com.yugabyte.yw.commissioner.HealthChecker;
import com.yugabyte.yw.common.config.DummyRuntimeConfigFactoryImpl;
import com.yugabyte.yw.common.config.RuntimeConfGetter;
import com.yugabyte.yw.common.config.RuntimeConfigFactory;
import com.yugabyte.yw.common.config.UniverseConfKeys;
import com.yugabyte.yw.common.gflags.GFlagsValidation;
import com.yugabyte.yw.forms.DatabaseUserDropFormData;
import com.yugabyte.yw.forms.DatabaseUserFormData;
import com.yugabyte.yw.forms.RunQueryFormData;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams.Cluster;
import com.yugabyte.yw.models.Universe;
import com.yugabyte.yw.models.helpers.NodeDetails;
import java.util.ArrayList;
import java.util.List;
import java.util.Optional;
import java.util.stream.Collectors;
import junitparams.JUnitParamsRunner;
import junitparams.Parameters;
import kamon.instrumentation.play.GuiceModule;
import org.junit.Before;
import org.junit.Test;
import org.junit.runner.RunWith;
import org.mockito.ArgumentCaptor;
import org.pac4j.play.LogoutController;
import org.slf4j.LoggerFactory;
import play.Application;
import play.inject.guice.GuiceApplicationBuilder;

@RunWith(JUnitParamsRunner.class)
public class YsqlQueryExecutorTest extends PlatformGuiceApplicationBaseTest {

  protected Config mockRuntimeConfig;
  protected NodeUniverseManager mockNodeUniverseManager;
  protected GFlagsValidation mockGFlagsValidation;
  protected HealthChecker healthChecker;
  protected LogoutController mockLogoutController;

  @Override
  protected Application provideApplication() {
    mockRuntimeConfig = mock(Config.class);
    mockNodeUniverseManager = mock(NodeUniverseManager.class);
    mockGFlagsValidation = mock(GFlagsValidation.class);
    healthChecker = mock(HealthChecker.class);
    mockLogoutController = mock(LogoutController.class);
    return new GuiceApplicationBuilder()
        .disable(GuiceModule.class)
        .configure(testDatabase())
        .overrides(bind(NodeUniverseManager.class).toInstance(mockNodeUniverseManager))
        .overrides(bind(GFlagsValidation.class).toInstance(mockGFlagsValidation))
        .overrides(bind(HealthChecker.class).toInstance(healthChecker))
        .overrides(bind(LogoutController.class).toInstance(mockLogoutController))
        .overrides(
            bind(RuntimeConfigFactory.class)
                .toInstance(new DummyRuntimeConfigFactoryImpl(mockRuntimeConfig)))
        .overrides(
            bind(CustomWsClientFactory.class).toProvider(CustomWsClientFactoryProvider.class))
        .build();
  }

  protected RuntimeConfigFactory mockRuntimeConfigFactory;
  protected RuntimeConfGetter mockConfGetter;
  protected YsqlQueryExecutor ysqlQueryExecutor;
  protected Universe universe;
  protected UniverseDefinitionTaskParams details;
  protected Cluster cluster;
  protected NodeDetails node;
  protected ShellResponse failureResponse;
  protected DatabaseUserFormData dbForm;

  @Before
  public void setUp() {
    mockRuntimeConfigFactory = mock(RuntimeConfigFactory.class);
    mockConfGetter = mock(RuntimeConfGetter.class);
    when(mockRuntimeConfigFactory.forUniverse(any())).thenReturn(mockRuntimeConfig);
    when(mockRuntimeConfigFactory.forCustomer(any())).thenReturn(mockRuntimeConfig);
    when(mockRuntimeConfig.getBoolean("yb.cloud.enabled")).thenReturn(true);
    when(mockRuntimeConfig.getLong("yb.ysql_timeout_secs")).thenReturn(180L);
    when(mockConfGetter.getConfForScope(any(Universe.class), eq(UniverseConfKeys.ysqlTimeoutSecs)))
        .thenReturn(180L);

    ysqlQueryExecutor =
        spy(
            new YsqlQueryExecutor(
                mockRuntimeConfigFactory, mockNodeUniverseManager, mockGFlagsValidation));
    ysqlQueryExecutor.confGetter = mockConfGetter;

    universe = mock(Universe.class);
    when(universe.getVersions()).thenReturn(ImmutableList.of("2.15.0.0-b1"));

    details = mock(UniverseDefinitionTaskParams.class);
    details.communicationPorts = new UniverseDefinitionTaskParams.CommunicationPorts();
    details.communicationPorts.internalYsqlServerRpcPort = 6433;
    when(universe.getUniverseDetails()).thenReturn(details);

    cluster =
        new Cluster(
            UniverseDefinitionTaskParams.ClusterType.PRIMARY,
            new UniverseDefinitionTaskParams.UserIntent());
    when(details.getPrimaryCluster())
        .thenReturn(
            new Cluster(
                UniverseDefinitionTaskParams.ClusterType.PRIMARY,
                new UniverseDefinitionTaskParams.UserIntent()));

    node = new NodeDetails();
    node.isMaster = true;
    node.isTserver = true;

    failureResponse = new ShellResponse();
    failureResponse.code = 1;
    failureResponse.message = "Failed!";

    dbForm = new DatabaseUserFormData();
    dbForm.dbName = "yugabyte";
    dbForm.password = "admin";
    dbForm.username = "admin";
    dbForm.ycqlAdminPassword = "cassandra";
    dbForm.ycqlAdminUsername = "cassandra";
    dbForm.ysqlAdminPassword = "yugabyte";
    dbForm.ysqlAdminUsername = "yugabyte";
  }

  @Test
  @Parameters({"false, 200", "true, 500", "true, 400"})
  public void createUser(boolean failure, int errorCode) {
    when(universe.getMasterLeaderNode()).thenReturn(errorCode == 500 ? null : node);
    when(mockNodeUniverseManager.runYsqlCommand(
            any(), any(), any(), any(), anyLong(), anyBoolean(), anyBoolean(), anyBoolean()))
        .thenReturn(errorCode == 400 ? failureResponse : new ShellResponse());
    if (failure) {
      PlatformServiceException exception =
          assertThrows(
              PlatformServiceException.class, () -> ysqlQueryExecutor.createUser(universe, dbForm));
      assertEquals(errorCode, exception.getHttpStatus());
    } else {
      ysqlQueryExecutor.createUser(universe, dbForm);
    }
  }

  @Test
  @Parameters({"false, 200", "true, 500", "true, 400"})
  public void createRestrictedUser(boolean failure, int errorCode) {
    when(universe.getMasterLeaderNode()).thenReturn(errorCode == 500 ? null : node);
    when(mockNodeUniverseManager.runYsqlCommand(
            any(), any(), any(), any(), anyLong(), anyBoolean(), anyBoolean(), anyBoolean()))
        .thenReturn(errorCode == 400 ? failureResponse : new ShellResponse());
    if (failure) {
      PlatformServiceException exception =
          assertThrows(
              PlatformServiceException.class,
              () -> ysqlQueryExecutor.createRestrictedUser(universe, dbForm));
      assertEquals(errorCode, exception.getHttpStatus());
    } else {
      ysqlQueryExecutor.createRestrictedUser(universe, dbForm);
    }
  }

  // The built-in roles can be dropped with DROP ROLE only up to YSQL 11.
  @Test
  @Parameters({"11, true", "15, false"})
  public void createUserRemovesServerFileRoles(int ysqlMajorVersion, boolean usesDropRole)
      throws Exception {
    mockUniverseOnYsqlMajorVersion(ysqlMajorVersion);
    ysqlQueryExecutor.createUser(universe, dbForm);
    assertServerFileRolesRemoval(usesDropRole);
  }

  @Test
  @Parameters({"11, true", "15, false"})
  public void createRestrictedUserRemovesServerFileRoles(int ysqlMajorVersion, boolean usesDropRole)
      throws Exception {
    mockUniverseOnYsqlMajorVersion(ysqlMajorVersion);
    ysqlQueryExecutor.createRestrictedUser(universe, dbForm);
    assertServerFileRolesRemoval(usesDropRole);
  }

  @Test
  public void deleteServerFileRoles() {
    when(universe.getMasterLeaderNode()).thenReturn(node);
    when(mockNodeUniverseManager.runYsqlCommand(
            any(), any(), any(), any(), anyLong(), anyBoolean(), anyBoolean(), anyBoolean()))
        .thenReturn(new ShellResponse());
    ysqlQueryExecutor.deleteServerFileRoles(universe, "template1");
    assertServerFileRolesRemoval(false /* usesDropRole */);
  }

  private void mockUniverseOnYsqlMajorVersion(int ysqlMajorVersion) throws Exception {
    when(universe.getMasterLeaderNode()).thenReturn(node);
    when(mockGFlagsValidation.getYsqlMajorVersion(any())).thenReturn(Optional.of(ysqlMajorVersion));
    when(mockNodeUniverseManager.runYsqlCommand(
            any(), any(), any(), any(), anyLong(), anyBoolean(), anyBoolean(), anyBoolean()))
        .thenReturn(new ShellResponse());
  }

  private void assertServerFileRolesRemoval(boolean usesDropRole) {
    ArgumentCaptor<String> queries = ArgumentCaptor.forClass(String.class);
    verify(mockNodeUniverseManager, atLeastOnce())
        .runYsqlCommand(
            any(),
            any(),
            any(),
            queries.capture(),
            anyLong(),
            anyBoolean(),
            anyBoolean(),
            anyBoolean());
    boolean dropsRoles = queries.getAllValues().stream().anyMatch(q -> q.contains("DROP ROLE"));
    boolean deletesFromCatalog =
        queries.getAllValues().stream().anyMatch(q -> q.contains("DELETE FROM pg_authid"));
    assertEquals(usesDropRole, dropsRoles);
    assertEquals(!usesDropRole, deletesFromCatalog);
    // Once the roles are gone, repeating this must not bump the catalog version.
    boolean bumpsVersionOnlyIfRolesExist =
        queries.getAllValues().stream()
            .anyMatch(
                q ->
                    q.contains(
                        "yb_increment_all_db_catalog_versions(true) WHERE EXISTS "
                            + "(SELECT 1 FROM pg_authid"));
    assertEquals(!usesDropRole, bumpsVersionOnlyIfRolesExist);
  }

  @Test
  @Parameters({"false, 200", "true, 500", "true, 400"})
  public void deleteUser(boolean failure, int errorCode) {
    DatabaseUserDropFormData dropForm = new DatabaseUserDropFormData();
    dropForm.username = "admin";
    dropForm.dbName = "yugabyte";

    when(universe.getMasterLeaderNode()).thenReturn(errorCode == 500 ? null : node);
    when(mockNodeUniverseManager.runYsqlCommand(
            any(), any(), any(), any(), anyLong(), anyBoolean(), anyBoolean(), anyBoolean()))
        .thenReturn(errorCode == 400 ? failureResponse : new ShellResponse());
    if (failure) {
      PlatformServiceException exception =
          assertThrows(
              PlatformServiceException.class, () -> ysqlQueryExecutor.dropUser(universe, dropForm));
      assertEquals(errorCode, exception.getHttpStatus());
    } else {
      ysqlQueryExecutor.dropUser(universe, dropForm);
    }
  }

  @Test
  public void testExecuteQueryInNodeShellDisablesCommandLogging() {
    RunQueryFormData queryParams = new RunQueryFormData();
    queryParams.setDbName("postgres");
    queryParams.setQuery("SELECT query, calls FROM pg_stat_statements");

    when(mockNodeUniverseManager.runYsqlCommand(
            eq(node),
            eq(universe),
            eq("postgres"),
            anyString(),
            eq(180L),
            anyBoolean(),
            anyBoolean(),
            eq(false)))
        .thenReturn(new ShellResponse());

    ysqlQueryExecutor.executeQueryInNodeShell(universe, queryParams, node, false);

    verify(mockNodeUniverseManager)
        .runYsqlCommand(
            eq(node),
            eq(universe),
            eq("postgres"),
            anyString(),
            eq(180L),
            anyBoolean(),
            anyBoolean(),
            eq(false));
  }

  @Test
  public void testExecuteQueryInNodeShellLogsCommandByDefault() {
    RunQueryFormData queryParams = new RunQueryFormData();
    queryParams.setDbName("postgres");
    queryParams.setQuery("SELECT 1");

    when(mockNodeUniverseManager.runYsqlCommand(
            eq(node),
            eq(universe),
            eq("postgres"),
            anyString(),
            eq(180L),
            anyBoolean(),
            anyBoolean(),
            eq(true)))
        .thenReturn(new ShellResponse());

    ysqlQueryExecutor.executeQueryInNodeShell(universe, queryParams, node);

    verify(mockNodeUniverseManager)
        .runYsqlCommand(
            eq(node),
            eq(universe),
            eq("postgres"),
            anyString(),
            eq(180L),
            anyBoolean(),
            anyBoolean(),
            eq(true));
  }

  @Test
  public void testExecuteQueryBatchInNodeShellDisablesCommandLogging() {
    List<String> queries = List.of("INSERT INTO slow_queries_data VALUES ('secret query')");

    when(mockNodeUniverseManager.runYsqlBatchCommands(
            eq(node),
            eq(universe),
            eq(Util.SYSTEM_PLATFORM_DB),
            eq(queries),
            eq(180L),
            anyBoolean(),
            anyBoolean(),
            eq(false)))
        .thenReturn(new ShellResponse());

    ysqlQueryExecutor.executeQueryBatchInNodeShell(
        universe, Util.SYSTEM_PLATFORM_DB, queries, node, false);

    verify(mockNodeUniverseManager)
        .runYsqlBatchCommands(
            eq(node),
            eq(universe),
            eq(Util.SYSTEM_PLATFORM_DB),
            eq(queries),
            eq(180L),
            anyBoolean(),
            anyBoolean(),
            eq(false));
  }

  @Test
  @Parameters({"true", "false"})
  public void testParseErrorLogsResponseOnlyWhenLoggingEnabled(boolean logCmdOutput) {
    RunQueryFormData queryParams = new RunQueryFormData();
    queryParams.setDbName("postgres");
    queryParams.setQuery("SELECT query FROM pg_stat_statements");
    when(mockNodeUniverseManager.runYsqlCommand(
            any(), any(), any(), any(), anyLong(), anyBoolean(), anyBoolean(), anyBoolean()))
        .thenReturn(
            ShellResponse.create(0, " jsonb_agg\n---\n [{\"query\": sentinel_query}]\n(1 row)"));
    List<JsonNode> results = new ArrayList<>();

    List<String> logged =
        loggedErrors(
            YsqlQueryExecutor.class,
            () ->
                results.add(
                    ysqlQueryExecutor.executeQueryInNodeShell(
                        universe, queryParams, node, logCmdOutput)));

    assertTrue(results.get(0).has("error"));
    assertEquals(1, logged.size());
    assertEquals(logged.get(0), logCmdOutput, logged.get(0).contains("sentinel_query"));
  }

  @Test
  @Parameters({"true", "false"})
  public void testFailedQueriesLogOutputOnlyWhenLoggingEnabled(boolean logCmdOutput) {
    RunQueryFormData queryParams = new RunQueryFormData();
    queryParams.setDbName("postgres");
    queryParams.setQuery("SELECT 1");
    ShellResponse failure = ShellResponse.create(1, "ERROR:  sentinel_query");
    when(mockNodeUniverseManager.runYsqlCommand(
            any(), any(), any(), any(), anyLong(), anyBoolean(), anyBoolean(), anyBoolean()))
        .thenReturn(failure);
    when(mockNodeUniverseManager.runYsqlBatchCommands(
            any(), any(), any(), any(), anyLong(), anyBoolean(), anyBoolean(), anyBoolean()))
        .thenReturn(failure);
    List<JsonNode> results = new ArrayList<>();

    List<String> logged =
        loggedErrors(
            ShellResponse.class,
            () -> {
              results.add(
                  ysqlQueryExecutor.executeQueryInNodeShell(
                      universe, queryParams, node, logCmdOutput));
              results.add(
                  ysqlQueryExecutor.executeQueryBatchInNodeShell(
                      universe, "postgres", List.of("SELECT 1"), node, logCmdOutput));
            });

    assertEquals(2, logged.size());
    for (String line : logged) {
      assertEquals(line, logCmdOutput, line.contains("sentinel_query"));
    }
    // Callers get the output either way.
    for (JsonNode result : results) {
      assertEquals("ERROR:  sentinel_query", result.get("error").asText());
    }
  }

  private static List<String> loggedErrors(Class<?> loggerClass, Runnable action) {
    Logger logger = (Logger) LoggerFactory.getLogger(loggerClass);
    ListAppender<ILoggingEvent> appender = new ListAppender<>();
    appender.start();
    logger.addAppender(appender);
    try {
      action.run();
    } finally {
      logger.detachAppender(appender);
    }
    return appender.list.stream()
        .filter(event -> Level.ERROR.equals(event.getLevel()))
        .map(ILoggingEvent::getFormattedMessage)
        .collect(Collectors.toList());
  }

  @Test
  @Parameters({"yugabyte", "postgres", "yb_superuser"})
  public void dropSystemUser(String username) {
    DatabaseUserDropFormData dropForm = new DatabaseUserDropFormData();
    dropForm.username = username;
    dropForm.dbName = "yugabyte";
    PlatformServiceException exception =
        assertThrows(
            PlatformServiceException.class, () -> ysqlQueryExecutor.dropUser(universe, dropForm));
    assertEquals(400, exception.getHttpStatus());
  }
}
