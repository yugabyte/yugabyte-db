/*
 * Copyright 2021 YugabyteDB, Inc. and Contributors
 *
 * Licensed under the Polyform Free Trial License 1.0.0 (the "License"); you
 * may not use this file except in compliance with the License. You
 * may obtain a copy of the License at
 *
 * http://github.com/YugaByte/yugabyte-db/blob/master/licenses/POLYFORM-FREE-TRIAL-LICENSE-1.0.0.txt
 */

package com.yugabyte.yw.controllers;

import static com.yugabyte.yw.common.AssertHelper.assertAuditEntry;
import static com.yugabyte.yw.common.AssertHelper.assertBadRequest;
import static com.yugabyte.yw.common.AssertHelper.assertErrorNodeValue;
import static com.yugabyte.yw.common.AssertHelper.assertErrorResponse;
import static com.yugabyte.yw.common.AssertHelper.assertOk;
import static com.yugabyte.yw.common.AssertHelper.assertPlatformException;
import static com.yugabyte.yw.common.ModelFactory.createUniverse;
import static org.junit.Assert.assertEquals;
import static org.junit.Assert.assertNotNull;
import static org.junit.Assert.assertNull;
import static org.mockito.ArgumentMatchers.any;
import static org.mockito.ArgumentMatchers.eq;
import static org.mockito.Mockito.never;
import static org.mockito.Mockito.times;
import static org.mockito.Mockito.verify;
import static org.mockito.Mockito.when;
import static play.test.Helpers.contentAsString;

import com.fasterxml.jackson.databind.JsonNode;
import com.fasterxml.jackson.databind.node.ArrayNode;
import com.fasterxml.jackson.databind.node.ObjectNode;
import com.google.common.collect.ImmutableMap;
import com.yugabyte.yw.commissioner.Common.CloudType;
import com.yugabyte.yw.common.ConfigHelper;
import com.yugabyte.yw.common.FakeDBApplication;
import com.yugabyte.yw.common.ModelFactory;
import com.yugabyte.yw.common.config.UniverseConfKeys;
import com.yugabyte.yw.common.gflags.GFlagsUtil;
import com.yugabyte.yw.controllers.handlers.UniverseYbDbAdminHandler;
import com.yugabyte.yw.forms.ConfigureDBApiParams;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams.UserIntent.MultiTenancyConfig;
import com.yugabyte.yw.forms.UniverseTaskParams.CommunicationPorts;
import com.yugabyte.yw.models.Customer;
import com.yugabyte.yw.models.Universe;
import com.yugabyte.yw.models.helpers.TaskType;
import java.util.UUID;
import junitparams.JUnitParamsRunner;
import junitparams.Parameters;
import org.junit.Test;
import org.junit.runner.RunWith;
import org.mockito.ArgumentCaptor;
import org.mockito.Mockito;
import play.libs.Json;
import play.mvc.Http;
import play.mvc.Result;
import play.test.Helpers;

@RunWith(JUnitParamsRunner.class)
public class UniverseYbDbAdminControllerTest extends UniverseControllerTestBase {

  @Test
  public void testRunQueryWithInvalidUniverse() throws Exception {
    // Setting insecure mode.
    ConfigHelper configHelper = new ConfigHelper();
    configHelper.loadConfigToDB(
        ConfigHelper.ConfigType.Security, ImmutableMap.of("level", "insecure"));

    Customer c2 = ModelFactory.testCustomer("tc2", "Test Customer 2");
    Universe u = createUniverse(c2.getId());
    ObjectNode bodyJson = Json.newObject();
    String url =
        "/api/customers/" + customer.getUuid() + "/universes/" + u.getUniverseUUID() + "/run_query";
    Http.RequestBuilder request =
        Helpers.fakeRequest("POST", url)
            .header("X-AUTH-TOKEN", authToken)
            .bodyJson(bodyJson)
            .header("Origin", "https://" + UniverseYbDbAdminHandler.LEARN_DOMAIN_NAME);
    Result result = routeWithYWErrHandler(request);
    assertBadRequest(
        result,
        String.format(
            "Universe %s doesn't belong to Customer %s", u.getUniverseUUID(), customer.getUuid()));
    assertAuditEntry(0, customer.getUuid());
  }

  @Test
  // @formatter:off
  @Parameters({
    // cloud customer, normal username
    "true,  foo, foo, baz, baz, true, true,",
    // not cloud customer
    "false, foo, foo, baz, baz, false, false, Invalid Customer type",
    // cloud customer, double quotes in username
    "true,  foo, foo, ba\"z, baz, false, false, Invalid username",
    // cloud customer, username surrounded by double quotes
    "true,  foo, foo, \"baz\", baz, true, true,",
    // cloud customer, username surrounded by double quotes + double quotes inside
    "true,  foo, foo, \"ba\"z\", baz, false, false, Invalid username",
    // cloud customer, backslash in username
    "true,  foo, foo, ba\\z, baz, true, true,",
    // cloud customer, only YSQL user
    "true, foo,, baz, baz, true, false,",
    // cloud customer, only YCQL user
    "true,, foo, baz, baz, false, true,",
    // cloud customer, neither YSQL nor YCQL user
    "true,,, baz, baz, false, false, Need to provide YSQL and/or YCQL username.",
  })
  // @formatter:on
  public void testCreateUserInDB(
      boolean isCloudCustomer,
      String ysqlAdminUsername,
      String ycqlAdminUsername,
      String username,
      String password,
      boolean ysqlProcessed,
      boolean ycqlProcessed,
      String responseError) {
    Universe u = createUniverse(customer.getId());
    if (isCloudCustomer) {
      when(mockRuntimeConfig.getBoolean("yb.cloud.enabled")).thenReturn(true);
    }
    ObjectNode bodyJson =
        Json.newObject()
            .put("ycqlAdminUsername", ycqlAdminUsername)
            .put("ysqlAdminUsername", ysqlAdminUsername)
            .put("ycqlAdminPassword", "bar")
            .put("ysqlAdminPassword", "bar")
            .put("dbName", "test")
            .put("username", username)
            .put("password", password);
    String url =
        "/api/customers/"
            + customer.getUuid()
            + "/universes/"
            + u.getUniverseUUID()
            + "/create_db_credentials";
    if (ycqlProcessed || ysqlProcessed) {
      Result result = doRequestWithAuthTokenAndBody("POST", url, authToken, bodyJson);
      Mockito.verify(mockYcqlQueryExecutor, times(ycqlProcessed ? 1 : 0)).createUser(any(), any());
      Mockito.verify(mockYsqlQueryExecutor, times(ysqlProcessed ? 1 : 0)).createUser(any(), any());
      assertOk(result);
      assertAuditEntry(1, customer.getUuid());
    } else {
      Result result =
          assertPlatformException(
              () -> doRequestWithAuthTokenAndBody("POST", url, authToken, bodyJson));
      Mockito.verifyNoMoreInteractions(mockYcqlQueryExecutor, mockYsqlQueryExecutor);
      assertErrorResponse(result, responseError);
      assertAuditEntry(0, customer.getUuid());
    }
  }

  @Test
  // @formatter:off
  @Parameters({
    // cloud customer, normal username
    "true,  baz, baz, baz, baz, true, true,",
    // not cloud customer
    "false, baz, baz, baz, baz, false, false, Invalid Customer type",
    // cloud customer, double quotes in username
    "true,  ba\"z, baz, baz, baz, false, false, Invalid username",
    // cloud customer, usernames surrounded by double quotes
    "true,  \"baz\", baz, \"baz\", baz, true, true,",
    // cloud customer, double quotes in username which surrounded by double quotes
    "true,  \"ba\"z\", baz, baz, baz, false, false, Invalid username",
    // cloud customer, backslash in username
    "true,  ba\\z, baz, baz, baz, true, true,",
    // cloud customer, only YSQL user
    "true,  baz, baz,,, true, false,",
    // cloud customer, only YSQL user, YCQL user is set as ""
    "true,  baz, baz, \"\", baz, true, false,",
    // cloud customer, only YCQL user
    "true,,, baz, baz, false, true,",
    // cloud customer, only YCQL user, YSQL user is set as ""
    "true, \"\", baz, baz, baz, false, true,",
    // cloud customer, neither YSQL nor YCQL user
    "true,,,,, false, false, Need to provide YSQL and/or YCQL username.",
    // non-cloud customer but change in password of default user
    "false, yugabyte, Admin@321, cassandra, Admin@321, true, true,"
  })
  // @formatter:on
  public void testSetDatabaseCredentials(
      boolean isCloudCustomer,
      String ysqlAdminUsername,
      String ysqlPassword,
      String ycqlAdminUsername,
      String ycqlPassword,
      boolean ysqlProcessed,
      boolean ycqlProcessed,
      String responseError) {
    Universe u = createUniverse(customer.getId());
    UniverseDefinitionTaskParams details = u.getUniverseDetails();
    UniverseDefinitionTaskParams.UserIntent userIntent = details.getPrimaryCluster().userIntent;
    userIntent.enableYSQLAuth = true;
    userIntent.enableYCQLAuth = true;
    details.upsertPrimaryCluster(userIntent, null, null);
    u.setUniverseDetails(details);
    u.save();
    if (isCloudCustomer) {
      when(mockRuntimeConfig.getBoolean("yb.cloud.enabled")).thenReturn(true);
    }
    ObjectNode bodyJson =
        Json.newObject()
            .put("ycqlAdminUsername", ycqlAdminUsername)
            .put("ysqlAdminUsername", ysqlAdminUsername)
            .put("ycqlCurrAdminPassword", "Admin@123")
            .put("ysqlCurrAdminPassword", "Admin@123")
            .put("ycqlAdminPassword", ycqlPassword)
            .put("ysqlAdminPassword", ysqlPassword)
            .put("dbName", "test");
    String url =
        "/api/customers/"
            + customer.getUuid()
            + "/universes/"
            + u.getUniverseUUID()
            + "/update_db_credentials";
    if (ycqlProcessed || ysqlProcessed) {
      Result result = doRequestWithAuthTokenAndBody("POST", url, authToken, bodyJson);
      Mockito.verify(mockYcqlQueryExecutor, times(ycqlProcessed ? 1 : 0))
          .updateAdminPassword(any(), any());
      Mockito.verify(mockYsqlQueryExecutor, times(ysqlProcessed ? 1 : 0))
          .updateAdminPassword(any(), any());
      assertOk(result);
      assertAuditEntry(1, customer.getUuid());
    } else {
      Result result =
          assertPlatformException(
              () -> doRequestWithAuthTokenAndBody("POST", url, authToken, bodyJson));
      Mockito.verifyNoMoreInteractions(mockYcqlQueryExecutor, mockYsqlQueryExecutor);
      assertErrorResponse(result, responseError);
      assertAuditEntry(0, customer.getUuid());
    }
  }

  @Test
  public void testSetOldDatabaseCredentials() {
    Universe u = createUniverse(customer.getId());
    UniverseDefinitionTaskParams details = u.getUniverseDetails();
    UniverseDefinitionTaskParams.UserIntent userIntent = details.getPrimaryCluster().userIntent;
    userIntent.enableYSQLAuth = true;
    userIntent.enableYCQLAuth = true;
    details.upsertPrimaryCluster(userIntent, null, null);
    u.setUniverseDetails(details);
    u.save();
    ObjectNode bodyJson =
        Json.newObject()
            .put("ycqlAdminUsername", "cassandra")
            .put("ysqlAdminUsername", "yugabyte")
            .put("ycqlCurrAdminPassword", "Admin@123")
            .put("ysqlCurrAdminPassword", "Admin@123")
            .put("ycqlAdminPassword", "Admin@123")
            .put("ysqlAdminPassword", "Admin@123")
            .put("dbName", "test");
    String url =
        "/api/customers/"
            + customer.getUuid()
            + "/universes/"
            + u.getUniverseUUID()
            + "/update_db_credentials";

    // Test if provided new and old ycql password are same.
    Result result =
        assertPlatformException(
            () -> doRequestWithAuthTokenAndBody("POST", url, authToken, bodyJson));
    Mockito.verifyNoMoreInteractions(mockYcqlQueryExecutor, mockYsqlQueryExecutor);
    assertErrorResponse(result, "Please provide new YCQL password.");
    assertAuditEntry(0, customer.getUuid());
    bodyJson.put("ycqlAdminPassword", "Admin@321");
    // Test if provided new and old ysql password are same.
    result =
        assertPlatformException(
            () -> doRequestWithAuthTokenAndBody("POST", url, authToken, bodyJson));
    Mockito.verifyNoMoreInteractions(mockYcqlQueryExecutor, mockYsqlQueryExecutor);
    assertErrorResponse(result, "Please provide new YSQL password.");
    assertAuditEntry(0, customer.getUuid());
    bodyJson.put("ysqlAdminPassword", "Admin@321");
    // Test that checks passes when new passwords are provided.
    result = doRequestWithAuthTokenAndBody("POST", url, authToken, bodyJson);
    Mockito.verify(mockYcqlQueryExecutor, times(1)).updateAdminPassword(any(), any());
    Mockito.verify(mockYsqlQueryExecutor, times(1)).updateAdminPassword(any(), any());
    assertOk(result);
    assertAuditEntry(1, customer.getUuid());
  }

  @Test
  public void testSetDatabaseCredentialsWhenYSQLMajorUpgradeInProgress() {
    when(mockSoftwareUpgradeHelper.isYsqlMajorUpgradeIncomplete(any())).thenReturn(true);
    Universe u = createUniverse(customer.getId());
    UniverseDefinitionTaskParams details = u.getUniverseDetails();
    UniverseDefinitionTaskParams.UserIntent userIntent = details.getPrimaryCluster().userIntent;
    userIntent.enableYSQLAuth = true;
    userIntent.enableYCQLAuth = true;
    details.upsertPrimaryCluster(userIntent, null, null);
    u.setUniverseDetails(details);
    u.save();
    ObjectNode bodyJson =
        Json.newObject()
            .put("ycqlAdminUsername", "cassandra")
            .put("ysqlAdminUsername", "yugabyte")
            .put("ycqlCurrAdminPassword", "Admin@123")
            .put("ysqlCurrAdminPassword", "Admin@123")
            .put("ycqlAdminPassword", "Admin@123")
            .put("ysqlAdminPassword", "Admin@123")
            .put("dbName", "test");
    String url =
        "/api/customers/"
            + customer.getUuid()
            + "/universes/"
            + u.getUniverseUUID()
            + "/update_db_credentials";
    Result result =
        assertPlatformException(
            () -> doRequestWithAuthTokenAndBody("POST", url, authToken, bodyJson));
    assertBadRequest(
        result, "Cannot configure ysql admin password while YSQL major upgrade is in progress.");
  }

  @Test
  public void testConfigureYSQL() {
    Universe universe = createUniverse(customer.getId());
    updateUniverseAPIDetails(universe, false, false, true, false);
    ObjectNode bodyJson = Json.newObject().put("enableYSQL", true).put("enableYSQLAuth", false);
    String url =
        "/api/customers/"
            + customer.getUuid()
            + "/universes/"
            + universe.getUniverseUUID()
            + "/configure/ysql";
    Result result =
        assertPlatformException(
            () -> doRequestWithAuthTokenAndBody("POST", url, authToken, bodyJson));
    assertBadRequest(result, "Cannot enable YSQL if it was disabled earlier.");
    updateUniverseAPIDetails(universe, true, false, true, false);
    bodyJson.put("enableYSQL", true).put("ysqlPassword", "Admin@123");
    result =
        assertPlatformException(
            () -> doRequestWithAuthTokenAndBody("POST", url, authToken, bodyJson));
    assertBadRequest(result, "Cannot set password while YSQL auth is disabled.");
    bodyJson.put("enableYSQLAuth", true);
    bodyJson.remove("ysqlPassword");
    result =
        assertPlatformException(
            () -> doRequestWithAuthTokenAndBody("POST", url, authToken, bodyJson));
    assertBadRequest(result, "Required password to configure YSQL auth.");
    bodyJson.put("ysqlPassword", "Admin@123");
    UUID taskUUID = FakeDBApplication.buildTaskInfo(null, TaskType.CreateUniverse);
    when(mockCommissioner.submit(any(), any())).thenReturn(taskUUID);
    result = doRequestWithAuthTokenAndBody("POST", url, authToken, bodyJson);
    assertOk(result);
    result =
        assertPlatformException(
            () ->
                doRequestWithAuthTokenAndBody(
                    "POST", url, authToken, Json.newObject().put("enableYSQL", false)));
    assertBadRequest(
        result,
        "Disabling YSQL is not allowed. Please set yb.configure_db_api.allow_disable to allow"
            + " disable DB API");
  }

  @Test
  public void testConfigureYSQLDisableAuthWithYsqlHbaGFlag() {
    Universe universe = createUniverse(customer.getId());
    updateUniverseAPIDetails(universe, true, true, true, false);
    Universe.saveDetails(
        universe.getUniverseUUID(),
        u ->
            u.getUniverseDetails()
                .getPrimaryCluster()
                .userIntent
                .tserverGFlags
                .put(GFlagsUtil.YSQL_HBA_CONF_CSV, "host all all all md5"));
    ObjectNode bodyJson =
        Json.newObject()
            .put("enableYSQL", true)
            .put("enableYSQLAuth", false)
            .put("ysqlPassword", "Admin@123");
    String url =
        "/api/customers/"
            + customer.getUuid()
            + "/universes/"
            + universe.getUniverseUUID()
            + "/configure/ysql";
    Result result =
        assertPlatformException(
            () -> doRequestWithAuthTokenAndBody("POST", url, authToken, bodyJson));
    assertBadRequest(
        result, "Cannot disable YSQL auth while ysql_hba_conf_csv or ysql_hba_conf is set.");
  }

  @Test
  public void testConfigureYSQLValidateParamsOnly() {
    Universe universe = createUniverse(customer.getId());
    updateUniverseAPIDetails(universe, true, false, true, false);
    ObjectNode bodyJson =
        Json.newObject()
            .put("enableYSQL", true)
            .put("enableYSQLAuth", true)
            .put("ysqlPassword", "Admin@123")
            .put("validateParams", true);
    String url =
        "/api/customers/"
            + customer.getUuid()
            + "/universes/"
            + universe.getUniverseUUID()
            + "/configure/ysql";
    Result result = doRequestWithAuthTokenAndBody("POST", url, authToken, bodyJson);
    assertOk(result);
    JsonNode resultJson = Json.parse(contentAsString(result));
    assertNull("No taskUUID expected when validateParams is true", resultJson.get("taskUUID"));
    verify(mockCommissioner, never()).submit(any(), any());
    assertAuditEntry(0, customer.getUuid());
  }

  @Test
  public void testConfigureYSQLRunOnlyPrechecks() {
    Universe universe = createUniverse(customer.getId());
    updateUniverseAPIDetails(universe, true, false, true, false);
    ObjectNode bodyJson =
        Json.newObject()
            .put("enableYSQL", true)
            .put("enableYSQLAuth", true)
            .put("ysqlPassword", "Admin@123")
            .put("runOnlyPrechecks", true);
    String url =
        "/api/customers/"
            + customer.getUuid()
            + "/universes/"
            + universe.getUniverseUUID()
            + "/configure/ysql";
    UUID taskUUID = FakeDBApplication.buildTaskInfo(null, TaskType.ConfigureDBApis);
    when(mockCommissioner.submit(any(), any())).thenReturn(taskUUID);
    Result result = doRequestWithAuthTokenAndBody("POST", url, authToken, bodyJson);
    assertOk(result);
    JsonNode resultJson = Json.parse(contentAsString(result));
    assertNotNull("taskUUID expected when runOnlyPrechecks is true", resultJson.get("taskUUID"));
    verify(mockCommissioner, times(1)).submit(any(), any());
  }

  // configure/ysql applies the YSQL ports it sends and keeps the universe's value for the rest.
  @Test
  public void testConfigureYSQLKeepsPortsTheRequestLeavesOut() {
    Universe universe = createUniverse(customer.getId());
    updateUniverseAPIDetails(universe, true, false, true, false);
    UniverseDefinitionTaskParams details = universe.getUniverseDetails();
    details.communicationPorts.ysqlServerHttpPort = 13100;
    details.communicationPorts.internalYsqlServerRpcPort = 6440;
    universe.setUniverseDetails(details);
    universe.save();
    ObjectNode bodyJson = Json.newObject().put("enableYSQL", true);
    bodyJson.set("communicationPorts", Json.newObject().put("ysqlServerRpcPort", 5434));
    String url =
        "/api/customers/"
            + customer.getUuid()
            + "/universes/"
            + universe.getUniverseUUID()
            + "/configure/ysql";
    UUID taskUUID = FakeDBApplication.buildTaskInfo(null, TaskType.ConfigureDBApis);
    when(mockCommissioner.submit(any(), any())).thenReturn(taskUUID);
    Result result = doRequestWithAuthTokenAndBody("POST", url, authToken, bodyJson);
    assertOk(result);
    ArgumentCaptor<ConfigureDBApiParams> captor =
        ArgumentCaptor.forClass(ConfigureDBApiParams.class);
    verify(mockCommissioner).submit(eq(TaskType.ConfigureDBApis), captor.capture());
    CommunicationPorts ports = captor.getValue().communicationPorts;
    assertEquals(5434, ports.ysqlServerRpcPort);
    assertEquals(13100, ports.ysqlServerHttpPort);
    assertEquals(6440, ports.internalYsqlServerRpcPort);
  }

  // The port checks compare the requested ports with the universe's ports, not with themselves.
  @Test
  public void testConfigureDBApisPortChecks() {
    UUID taskUUID = FakeDBApplication.buildTaskInfo(null, TaskType.ConfigureDBApis);
    when(mockCommissioner.submit(any(), any())).thenReturn(taskUUID);

    Universe k8s = createUniverse("k8s-universe", customer.getId(), CloudType.kubernetes);
    updateUniverseAPIDetails(k8s, true, false, true, false);
    Result result =
        assertPlatformException(
            () -> sendConfigurePortsRequest(k8s, "ysql", "ysqlServerHttpPort", 13001));
    assertBadRequest(result, "Cannot change YSQL ports on k8s universe.");

    Universe vm = createUniverse(customer.getId());
    updateUniverseAPIDetails(vm, true, false, true, false);
    // 7000 is the master HTTP port.
    result =
        assertPlatformException(
            () -> sendConfigurePortsRequest(vm, "ysql", "ysqlServerRpcPort", 7000));
    assertBadRequest(
        result, "Invalid communicationPorts: masterHttpPort, ysqlServerRpcPort share port 7000.");

    assertOk(sendConfigurePortsRequest(vm, "ycql", "yqlServerRpcPort", 9043));
    ArgumentCaptor<ConfigureDBApiParams> captor =
        ArgumentCaptor.forClass(ConfigureDBApiParams.class);
    verify(mockCommissioner, times(1)).submit(any(), captor.capture());
    assertEquals(9043, captor.getValue().communicationPorts.yqlServerRpcPort);
    // The request does not change the universe's ports; the task does.
    assertEquals(
        9042,
        Universe.getOrBadRequest(vm.getUniverseUUID())
            .getUniverseDetails()
            .communicationPorts
            .yqlServerRpcPort);
  }

  private Result sendConfigurePortsRequest(
      Universe universe, String api, String portName, int port) {
    ObjectNode bodyJson = Json.newObject().put("enableYSQL", true).put("enableYCQL", true);
    bodyJson.set("communicationPorts", Json.newObject().put(portName, port));
    String url =
        "/api/customers/"
            + customer.getUuid()
            + "/universes/"
            + universe.getUniverseUUID()
            + "/configure/"
            + api;
    return doRequestWithAuthTokenAndBody("POST", url, authToken, bodyJson);
  }

  @Test
  public void testConfigureYSQLWhenYsqlMajorVersionUpgradeInMonitoringPhase() {
    when(mockSoftwareUpgradeHelper.isYsqlMajorUpgradeIncomplete(any())).thenReturn(true);
    Universe universe = createUniverse(customer.getId());
    updateUniverseAPIDetails(universe, true, false, true, false);
    ObjectNode bodyJson =
        Json.newObject()
            .put("enableYSQL", true)
            .put("enableYSQLAuth", true)
            .put("enableYSQLAuth", false);
    String url =
        "/api/customers/"
            + customer.getUuid()
            + "/universes/"
            + universe.getUniverseUUID()
            + "/configure/ysql";
    Result result =
        assertPlatformException(
            () -> doRequestWithAuthTokenAndBody("POST", url, authToken, bodyJson));
    assertBadRequest(
        result, "Cannot configure YSQL APIs as a major version upgrade is in progress.");
  }

  @Test
  public void testConfigureYCQL() {
    Universe universe = createUniverse(customer.getId());
    updateUniverseAPIDetails(universe, true, true, false, false);
    ObjectNode bodyJson = Json.newObject().put("enableYCQL", false).put("enableYCQLAuth", true);
    String url =
        "/api/customers/"
            + customer.getUuid()
            + "/universes/"
            + universe.getUniverseUUID()
            + "/configure/ycql";
    Result result =
        assertPlatformException(
            () -> doRequestWithAuthTokenAndBody("POST", url, authToken, bodyJson));
    assertBadRequest(result, "Cannot enable YCQL auth when API is disabled.");
    updateUniverseAPIDetails(universe, true, false, true, false);
    bodyJson.put("enableYCQL", true).put("enableYCQLAuth", false).put("ycqlPassword", "Admin@123");
    result =
        assertPlatformException(
            () -> doRequestWithAuthTokenAndBody("POST", url, authToken, bodyJson));
    assertBadRequest(result, "Cannot set password while YCQL auth is disabled.");
    bodyJson.put("enableYCQLAuth", true);
    bodyJson.remove("ycqlPassword");
    result =
        assertPlatformException(
            () -> doRequestWithAuthTokenAndBody("POST", url, authToken, bodyJson));
    assertBadRequest(result, "Required password to configure YCQL auth.");
    bodyJson.put("ycqlPassword", "Admin@123");
    UUID taskUUID = FakeDBApplication.buildTaskInfo(null, TaskType.CreateUniverse);
    when(mockCommissioner.submit(any(), any())).thenReturn(taskUUID);
    result = doRequestWithAuthTokenAndBody("POST", url, authToken, bodyJson);
    assertOk(result);
    result =
        assertPlatformException(
            () ->
                doRequestWithAuthTokenAndBody(
                    "POST", url, authToken, Json.newObject().put("enableYCQL", false)));
    assertBadRequest(
        result,
        "Disabling YCQL is not allowed. Please set yb.configure_db_api.allow_disable to allow"
            + " disable DB API");
  }

  @Test
  public void testConfigureYSQLEnableMultiTenancySkipsYcqlCheckWithRuntimeConf() {
    // skipYcqlPrecheck=true allows enabling multi-tenancy even when YCQL is on.
    Universe universe = createUniverse(customer.getId());
    updateUniverseAPIDetails(universe, true, false, true, false);
    prepareUniverseForMultiTenancy(universe);
    when(mockRuntimeConfig.getBoolean(UniverseConfKeys.allowMultiTenancy.getKey()))
        .thenReturn(true);
    when(mockRuntimeConfig.getBoolean(UniverseConfKeys.multitenancySkipYcqlPrecheck.getKey()))
        .thenReturn(true);

    ObjectNode multiTenancyJson = Json.newObject().put("enableQos", true);
    ObjectNode bodyJson =
        Json.newObject()
            .put("enableYSQL", true)
            .put("enableYSQLAuth", false)
            .set("multiTenancy", multiTenancyJson);
    String url =
        "/api/customers/"
            + customer.getUuid()
            + "/universes/"
            + universe.getUniverseUUID()
            + "/configure/ysql";
    UUID taskUUID = FakeDBApplication.buildTaskInfo(null, TaskType.ConfigureDBApis);
    when(mockCommissioner.submit(any(), any())).thenReturn(taskUUID);

    Result result = doRequestWithAuthTokenAndBody("POST", url, authToken, bodyJson);
    assertOk(result);
  }

  @Test
  public void testConfigureYSQLEnableMultiTenancyFailsWhenYcqlEnabledAndPrecheckNotSkipped() {
    // Default skipYcqlPrecheck=false should reject enabling multi-tenancy if YCQL is on.
    Universe universe = createUniverse(customer.getId());
    updateUniverseAPIDetails(universe, true, false, true, false);
    prepareUniverseForMultiTenancy(universe);
    when(mockRuntimeConfig.getBoolean(UniverseConfKeys.allowMultiTenancy.getKey()))
        .thenReturn(true);
    when(mockRuntimeConfig.getBoolean(UniverseConfKeys.multitenancySkipYcqlPrecheck.getKey()))
        .thenReturn(false);

    ObjectNode multiTenancyJson = Json.newObject().put("enableQos", true);
    ObjectNode bodyJson =
        Json.newObject()
            .put("enableYSQL", true)
            .put("enableYSQLAuth", false)
            .set("multiTenancy", multiTenancyJson);
    String url =
        "/api/customers/"
            + customer.getUuid()
            + "/universes/"
            + universe.getUniverseUUID()
            + "/configure/ysql";
    Result result =
        assertPlatformException(
            () -> doRequestWithAuthTokenAndBody("POST", url, authToken, bodyJson));
    assertBadRequest(
        result,
        String.format(
            "Universe %s has YCQL endpoint enabled, cannot enable multi-tenancy",
            universe.getName()));
  }

  @Test
  public void testConfigureYCQLEnableBlockedByMultiTenancyPrecheck() {
    // When YCQL is being enabled and skipYcqlPrecheck=false, the request must be rejected
    // because of the multi-tenancy YCQL precheck. Setting skipYcqlPrecheck=true allows it.
    Universe universe = createUniverse(customer.getId());
    updateUniverseAPIDetails(universe, true, false, false, false);
    UniverseDefinitionTaskParams details = universe.getUniverseDetails();
    UniverseDefinitionTaskParams.UserIntent userIntent = details.getPrimaryCluster().userIntent;
    userIntent.setMultiTenancy(new MultiTenancyConfig());
    userIntent.getMultiTenancy().setEnableQos(true);
    details.upsertPrimaryCluster(userIntent, null, null);
    universe.setUniverseDetails(details);
    universe.save();
    when(mockRuntimeConfig.getBoolean(UniverseConfKeys.multitenancySkipYcqlPrecheck.getKey()))
        .thenReturn(false);

    ObjectNode bodyJson =
        Json.newObject()
            .put("enableYCQL", true)
            .put("enableYCQLAuth", true)
            .put("ycqlPassword", "Admin@123");
    String url =
        "/api/customers/"
            + customer.getUuid()
            + "/universes/"
            + universe.getUniverseUUID()
            + "/configure/ycql";

    // skipYcqlPrecheck=false -> rejected.
    Result result =
        assertPlatformException(
            () -> doRequestWithAuthTokenAndBody("POST", url, authToken, bodyJson));
    assertBadRequest(
        result,
        String.format(
            "Universe %s cannot enable YCQL endpoint as multi-tenancy is enabled.",
            universe.getName()));

    // Flip skipYcqlPrecheck=true -> allowed.
    when(mockRuntimeConfig.getBoolean(UniverseConfKeys.multitenancySkipYcqlPrecheck.getKey()))
        .thenReturn(true);
    UUID taskUUID = FakeDBApplication.buildTaskInfo(null, TaskType.ConfigureDBApis);
    when(mockCommissioner.submit(any(), any())).thenReturn(taskUUID);
    result = doRequestWithAuthTokenAndBody("POST", url, authToken, bodyJson);
    assertOk(result);
  }

  @Test
  public void testConfigureYSQLDisableNotAllowedWhenMultiTenancyEnabled() {
    // Universe currently has multi-tenancy enabled. Disabling YSQL while keeping
    // multi-tenancy on must be rejected.
    Universe universe = createUniverse(customer.getId());
    updateUniverseAPIDetails(universe, true, false, true, false);
    prepareUniverseForMultiTenancy(universe);
    enableMultiTenancyOnUniverse(universe);
    when(mockRuntimeConfig.getBoolean(UniverseConfKeys.allowMultiTenancy.getKey()))
        .thenReturn(true);
    when(mockRuntimeConfig.getBoolean(UniverseConfKeys.allowDisableDBApis.getKey()))
        .thenReturn(true);
    when(mockRuntimeConfig.getBoolean(UniverseConfKeys.multitenancySkipYcqlPrecheck.getKey()))
        .thenReturn(true);

    ObjectNode multiTenancyJson = Json.newObject().put("enableQos", true);
    ObjectNode bodyJson =
        Json.newObject()
            .put("enableYSQL", false)
            .put("enableYSQLAuth", false)
            .set("multiTenancy", multiTenancyJson);
    String url =
        "/api/customers/"
            + customer.getUuid()
            + "/universes/"
            + universe.getUniverseUUID()
            + "/configure/ysql";
    Result result =
        assertPlatformException(
            () -> doRequestWithAuthTokenAndBody("POST", url, authToken, bodyJson));
    assertBadRequest(
        result,
        String.format(
            "Universe %s will undergo disable YSQL, cannot enable multi-tenancy",
            universe.getName()));
  }

  @Test
  public void testConfigureYSQLEnableMultiTenancyRequiresYsqlEnabled() {
    // Enabling multi-tenancy while YSQL is being disabled (or not enabled) in the same
    // request must be rejected.
    Universe universe = createUniverse(customer.getId());
    updateUniverseAPIDetails(universe, true, false, true, false);
    prepareUniverseForMultiTenancy(universe);
    when(mockRuntimeConfig.getBoolean(UniverseConfKeys.allowMultiTenancy.getKey()))
        .thenReturn(true);
    when(mockRuntimeConfig.getBoolean(UniverseConfKeys.allowDisableDBApis.getKey()))
        .thenReturn(true);
    when(mockRuntimeConfig.getBoolean(UniverseConfKeys.multitenancySkipYcqlPrecheck.getKey()))
        .thenReturn(true);

    ObjectNode multiTenancyJson = Json.newObject().put("enableQos", true);
    ObjectNode bodyJson =
        Json.newObject()
            .put("enableYSQL", false)
            .put("enableYSQLAuth", false)
            .set("multiTenancy", multiTenancyJson);
    String url =
        "/api/customers/"
            + customer.getUuid()
            + "/universes/"
            + universe.getUniverseUUID()
            + "/configure/ysql";
    Result result =
        assertPlatformException(
            () -> doRequestWithAuthTokenAndBody("POST", url, authToken, bodyJson));
    assertBadRequest(
        result,
        String.format(
            "Universe %s will undergo disable YSQL, cannot enable multi-tenancy",
            universe.getName()));
  }

  @Test
  public void testInvalidDbRoleAttribute() {
    Universe u = createUniverse(customer.getId());
    when(mockRuntimeConfig.getBoolean("yb.cloud.enabled")).thenReturn(true);

    ObjectNode bodyJson =
        Json.newObject()
            .put("ysqlAdminUsername", "yugabyte")
            .put("username", "test")
            .put("password", "Test@123")
            .put("dbName", "test");

    ObjectNode replication = Json.newObject();
    replication.put("name", "REPLICATION");

    ObjectNode test = Json.newObject();
    test.put("name", "test");

    ArrayNode dbRoleAttributesList = Json.newArray();
    dbRoleAttributesList.add(replication);
    dbRoleAttributesList.add(test);

    bodyJson.set("dbRoleAttributes", dbRoleAttributesList);

    String url1 =
        "/api/customers/"
            + customer.getUuid()
            + "/universes/"
            + u.getUniverseUUID()
            + "/create_restricted_db_credentials";

    Result result =
        assertPlatformException(
            () -> doRequestWithAuthTokenAndBody("POST", url1, authToken, bodyJson));
    Mockito.verifyNoMoreInteractions(mockYsqlQueryExecutor);
    JsonNode resultJson = Json.parse(contentAsString(result));
    assertErrorNodeValue(resultJson, "dbRoleAttributes[1].name", "Invalid value");
    assertAuditEntry(0, customer.getUuid());

    String url2 =
        "/api/customers/"
            + customer.getUuid()
            + "/universes/"
            + u.getUniverseUUID()
            + "/create_db_credentials";
    result =
        assertPlatformException(
            () -> doRequestWithAuthTokenAndBody("POST", url2, authToken, bodyJson));
    Mockito.verifyNoMoreInteractions(mockYsqlQueryExecutor, mockYcqlQueryExecutor);
    assertErrorNodeValue(resultJson, "dbRoleAttributes[1].name", "Invalid value");
    assertAuditEntry(0, customer.getUuid());
  }

  private void updateUniverseAPIDetails(
      Universe universe,
      boolean enableYSQL,
      boolean enableYSQLAuth,
      boolean enableYCQL,
      boolean enableYCQLAuth) {
    UniverseDefinitionTaskParams details = universe.getUniverseDetails();
    UniverseDefinitionTaskParams.UserIntent userIntent = details.getPrimaryCluster().userIntent;
    userIntent.enableYSQL = enableYSQL;
    userIntent.enableYSQLAuth = enableYSQLAuth;
    userIntent.enableYCQL = enableYCQL;
    userIntent.enableYCQLAuth = enableYCQLAuth;
    details.upsertPrimaryCluster(userIntent, null, null);
    universe.setUniverseDetails(details);
    universe.save();
  }

  private void prepareUniverseForMultiTenancy(Universe universe) {
    UniverseDefinitionTaskParams details = universe.getUniverseDetails();
    UniverseDefinitionTaskParams.UserIntent userIntent = details.getPrimaryCluster().userIntent;
    userIntent.ybSoftwareVersion =
        com.yugabyte.yw.common.Util.MULTITENANCY_SUPPORTED_DB_VERSION_STABLE;
    userIntent.setCpuCgroupConfigured(true);
    details.upsertPrimaryCluster(userIntent, null, null);
    universe.setUniverseDetails(details);
    universe.save();
  }

  private void enableMultiTenancyOnUniverse(Universe universe) {
    UniverseDefinitionTaskParams details = universe.getUniverseDetails();
    UniverseDefinitionTaskParams.UserIntent userIntent = details.getPrimaryCluster().userIntent;
    MultiTenancyConfig mtConfig = new MultiTenancyConfig();
    mtConfig.setEnableQos(true);
    userIntent.setMultiTenancy(mtConfig);
    details.upsertPrimaryCluster(userIntent, null, null);
    universe.setUniverseDetails(details);
    universe.save();
  }
}
