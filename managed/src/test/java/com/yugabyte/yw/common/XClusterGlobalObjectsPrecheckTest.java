// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.common;

import static org.hamcrest.CoreMatchers.containsString;
import static org.hamcrest.CoreMatchers.not;
import static org.hamcrest.MatcherAssert.assertThat;
import static org.junit.Assert.assertEquals;
import static org.junit.Assert.assertThrows;
import static org.junit.Assert.assertTrue;
import static org.mockito.ArgumentMatchers.any;
import static org.mockito.ArgumentMatchers.argThat;
import static org.mockito.ArgumentMatchers.eq;
import static org.mockito.Mockito.verifyNoInteractions;
import static org.mockito.Mockito.when;
import static play.mvc.Http.Status.BAD_REQUEST;
import static play.mvc.Http.Status.INTERNAL_SERVER_ERROR;

import com.yugabyte.yw.common.XClusterGlobalObjectsPrecheck.GlobalObjects;
import com.yugabyte.yw.common.XClusterGlobalObjectsPrecheck.MissingOnTarget;
import com.yugabyte.yw.common.XClusterGlobalObjectsPrecheck.Role;
import com.yugabyte.yw.common.config.UniverseConfKeys;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams.UserIntent;
import com.yugabyte.yw.models.Customer;
import com.yugabyte.yw.models.Universe;
import java.util.List;
import java.util.Map;
import java.util.Set;
import java.util.stream.Collectors;
import java.util.stream.IntStream;
import org.junit.Before;
import org.junit.Test;

public class XClusterGlobalObjectsPrecheckTest extends FakeDBApplication {

  private static final String CHECK_ENABLED_KEY =
      UniverseConfKeys.xClusterAutomaticDdlGlobalObjectsCheckEnabled.getKey();

  private static final String NO_GLOBAL_OBJECTS = "{\"roles\": [], \"tablespaces\": []}";

  private Universe sourceUniverse;
  private Universe targetUniverse;
  private XClusterGlobalObjectsPrecheck precheck;

  @Before
  public void setUp() {
    Customer customer = ModelFactory.testCustomer();
    // YSQL auth differs between the two, to check that each query uses its own universe's setting.
    sourceUniverse = createUniverseWithNodes("source-universe", customer, true /* ysqlAuth */);
    targetUniverse = createUniverseWithNodes("target-universe", customer, false /* ysqlAuth */);
    precheck = app.injector().instanceOf(XClusterGlobalObjectsPrecheck.class);
  }

  private static Universe createUniverseWithNodes(
      String name, Customer customer, boolean ysqlAuthEnabled) {
    Universe universe = ModelFactory.createUniverse(name, customer.getId());
    Universe.saveDetails(universe.getUniverseUUID(), ApiUtils.mockUniverseUpdater());
    return Universe.saveDetails(
        universe.getUniverseUUID(),
        u -> {
          UserIntent userIntent = u.getUniverseDetails().getPrimaryCluster().userIntent;
          userIntent.enableYSQL = true;
          userIntent.enableYSQLAuth = ysqlAuthEnabled;
        });
  }

  /** What ysqlsh prints for a query that returns one row with one jsonb column. */
  private static ShellResponse queryOutput(String json) {
    return ShellResponse.create(
        ShellResponse.ERROR_CODE_SUCCESS,
        " jsonb_build_object \n--------------------\n " + json + "\n(1 row)\n");
  }

  // Mocks the overload that takes authEnabled: the one without it ignores the timeout.
  private void mockQueryResponse(Universe universe, ShellResponse shellResponse) {
    boolean ysqlAuthEnabled =
        universe.getUniverseDetails().getPrimaryCluster().userIntent.isYSQLAuthEnabled();
    when(mockNodeUniverseManager.runYsqlCommand(
            any(),
            argThat(u -> u != null && universe.getUniverseUUID().equals(u.getUniverseUUID())),
            eq("template1"),
            eq(XClusterGlobalObjectsPrecheck.GLOBAL_OBJECTS_QUERY),
            eq(XClusterGlobalObjectsPrecheck.QUERY_TIMEOUT_SECS),
            eq(ysqlAuthEnabled)))
        .thenReturn(shellResponse);
  }

  private PlatformServiceException verifyFails() {
    return assertThrows(
        PlatformServiceException.class,
        () -> precheck.verifyGlobalObjectsExistOnTarget(sourceUniverse, targetUniverse));
  }

  private static Role role(boolean superuser, String... memberOf) {
    return new Role(superuser, Set.of(memberOf));
  }

  @Test
  public void testPassesWhenTargetHasEverythingTheSourceHas() {
    mockQueryResponse(
        sourceUniverse,
        queryOutput(
            "{\"roles\": [{\"name\": \"yugabyte\", \"memberOf\": [], \"superuser\": true},"
                + " {\"name\": \"app_owner\", \"memberOf\": [\"app_group\"], \"superuser\": false},"
                + " {\"name\": \"app_group\", \"memberOf\": [], \"superuser\": false}],"
                + " \"tablespaces\": [\"ts_east\"]}"));
    // The target also has a role, a membership, a superuser and a tablespace of its own.
    mockQueryResponse(
        targetUniverse,
        queryOutput(
            "{\"roles\": [{\"name\": \"yugabyte\", \"memberOf\": [], \"superuser\": true},"
                + " {\"name\": \"app_owner\", \"memberOf\": [\"app_group\", \"reporting\"],"
                + " \"superuser\": true},"
                + " {\"name\": \"app_group\", \"memberOf\": [], \"superuser\": false},"
                + " {\"name\": \"reporting\", \"memberOf\": [], \"superuser\": false}],"
                + " \"tablespaces\": [\"ts_east\", \"ts_west\"]}"));

    precheck.verifyGlobalObjectsExistOnTarget(sourceUniverse, targetUniverse);
  }

  @Test
  public void testFailsWithEveryKindOfMissingObject() {
    mockQueryResponse(
        sourceUniverse,
        queryOutput(
            "{\"roles\": [{\"name\": \"app_owner\", \"memberOf\": [\"app_group\"],"
                + " \"superuser\": false},"
                + " {\"name\": \"app_group\", \"memberOf\": [], \"superuser\": false},"
                + " {\"name\": \"dba\", \"memberOf\": [], \"superuser\": true},"
                + " {\"name\": \"auditor\", \"memberOf\": [], \"superuser\": false}],"
                + " \"tablespaces\": [\"ts_east\"]}"));
    mockQueryResponse(
        targetUniverse,
        queryOutput(
            "{\"roles\": [{\"name\": \"app_owner\", \"memberOf\": [], \"superuser\": false},"
                + " {\"name\": \"app_group\", \"memberOf\": [], \"superuser\": false},"
                + " {\"name\": \"dba\", \"memberOf\": [], \"superuser\": false}],"
                + " \"tablespaces\": []}"));

    PlatformServiceException exception = verifyFails();

    assertEquals(BAD_REQUEST, exception.getHttpStatus());
    String message = exception.getUserVisibleMessage();
    assertThat(
        message,
        containsString(
            "The following exist on the source universe 'source-universe' and are missing on the"
                + " target universe 'target-universe': roles [auditor]; superuser attribute of"
                + " roles [dba]; role memberships [app_owner in app_group]; tablespaces"
                + " [ts_east]."));
    // The user is told how to fix it and how to skip the check.
    assertThat(message, containsString("Create them on the target universe 'target-universe'"));
    assertThat(message, containsString(CHECK_ENABLED_KEY));
  }

  @Test
  public void testSkippedWhenDisabledOnSourceUniverse() {
    mutableConfigFactory.forUniverse(sourceUniverse).setValue(CHECK_ENABLED_KEY, "false");

    precheck.verifyGlobalObjectsExistOnTarget(sourceUniverse, targetUniverse);

    verifyNoInteractions(mockNodeUniverseManager);
  }

  @Test
  // The flag is read on the source universe only, like the other xCluster setup flags.
  public void testNotSkippedWhenDisabledOnTargetUniverseOnly() {
    mutableConfigFactory.forUniverse(targetUniverse).setValue(CHECK_ENABLED_KEY, "false");
    mockQueryResponse(
        sourceUniverse,
        queryOutput(
            "{\"roles\": [{\"name\": \"app_owner\", \"memberOf\": [], \"superuser\": false}],"
                + " \"tablespaces\": []}"));
    mockQueryResponse(targetUniverse, queryOutput(NO_GLOBAL_OBJECTS));

    assertEquals(BAD_REQUEST, verifyFails().getHttpStatus());
  }

  @Test
  // A universe that cannot be queried must not pass as a universe without global objects.
  public void testFailsWhenQueryFails() {
    mockQueryResponse(sourceUniverse, queryOutput(NO_GLOBAL_OBJECTS));
    mockQueryResponse(
        targetUniverse,
        ShellResponse.create(ShellResponse.ERROR_CODE_GENERIC_ERROR, "connection refused"));

    PlatformServiceException exception = verifyFails();

    assertEquals(INTERNAL_SERVER_ERROR, exception.getHttpStatus());
    assertThat(
        exception.getUserVisibleMessage(),
        containsString("failed to fetch them from universe 'target-universe'"));
    assertThat(exception.getUserVisibleMessage(), containsString(CHECK_ENABLED_KEY));
  }

  @Test
  public void testFailsWhenQueryOutputIsNotTheExpectedJson() {
    mockQueryResponse(sourceUniverse, queryOutput("{\"roles\": []}"));
    mockQueryResponse(targetUniverse, queryOutput(NO_GLOBAL_OBJECTS));

    PlatformServiceException exception = verifyFails();

    assertEquals(INTERNAL_SERVER_ERROR, exception.getHttpStatus());
    assertThat(
        exception.getUserVisibleMessage(),
        containsString("failed to fetch them from universe 'source-universe'"));
  }

  @Test
  public void testFailsWhenQueryReturnsNoRow() {
    mockQueryResponse(
        sourceUniverse, ShellResponse.create(ShellResponse.ERROR_CODE_SUCCESS, "(0 rows)\n"));
    mockQueryResponse(targetUniverse, queryOutput(NO_GLOBAL_OBJECTS));

    assertEquals(INTERNAL_SERVER_ERROR, verifyFails().getHttpStatus());
  }

  @Test
  public void testFailsWhenUniverseHasNoLiveTserver() {
    // A universe without nodes.
    targetUniverse = ModelFactory.createUniverse("empty-universe", sourceUniverse.getCustomerId());
    mockQueryResponse(sourceUniverse, queryOutput(NO_GLOBAL_OBJECTS));

    PlatformServiceException exception = verifyFails();

    assertEquals(INTERNAL_SERVER_ERROR, exception.getHttpStatus());
    assertThat(
        exception.getUserVisibleMessage(),
        containsString("failed to fetch them from universe 'empty-universe'"));
  }

  @Test
  // The role that is missing altogether is reported once, as a missing role: neither its own
  // memberships nor the memberships of other roles in it are listed again.
  public void testFindMissingOnTargetReportsMissingRoleOnce() {
    GlobalObjects source =
        new GlobalObjects(
            Map.of(
                "app_group", role(false, "parent_group"),
                "parent_group", role(false),
                "app_owner", role(true, "app_group", "pg_read_all_data")),
            Set.of());
    GlobalObjects target =
        new GlobalObjects(
            Map.of("parent_group", role(false), "app_owner", role(true)), Set.of("ts_west"));

    MissingOnTarget missingOnTarget =
        XClusterGlobalObjectsPrecheck.findMissingOnTarget(source, target);

    assertEquals(List.of("app_group"), List.copyOf(missingOnTarget.roles()));
    assertTrue(missingOnTarget.superuserRoles().isEmpty());
    // Built-in roles are not compared themselves, but a membership in one is.
    assertEquals(
        List.of("app_owner in pg_read_all_data"), List.copyOf(missingOnTarget.roleMemberships()));
    assertTrue(missingOnTarget.tablespaces().isEmpty());
  }

  @Test
  public void testErrorMessageListsOnlyTheFirstNames() {
    int roleCount = XClusterGlobalObjectsPrecheck.MAX_NAMES_LISTED + 5;
    Map<String, Role> sourceRoles =
        IntStream.range(0, roleCount)
            .boxed()
            .collect(Collectors.toMap(i -> String.format("role_%02d", i), i -> role(false)));
    MissingOnTarget missingOnTarget =
        XClusterGlobalObjectsPrecheck.findMissingOnTarget(
            new GlobalObjects(sourceRoles, Set.of()), new GlobalObjects(Map.of(), Set.of()));

    String message =
        XClusterGlobalObjectsPrecheck.buildErrorMessage(
            missingOnTarget, sourceUniverse, targetUniverse);

    assertEquals(roleCount, missingOnTarget.roles().size());
    assertThat(message, containsString("role_00, role_01"));
    assertThat(message, containsString("role_09 and 5 more]"));
    assertThat(message, not(containsString("role_10")));
    // Categories with nothing missing are left out.
    assertThat(message, not(containsString("tablespaces [")));
  }
}
