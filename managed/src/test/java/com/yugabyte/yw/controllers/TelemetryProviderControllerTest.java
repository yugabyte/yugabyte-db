/*
 * Copyright 2021 YugabyteDB, Inc. and Contributors
 *
 * Licensed under the Polyform Free Trial License 1.0.0 (the "License"); you
 * may not use this file except in compliance with the License. You
 * may obtain a copy of the License at
 *
 *
https://github.com/YugaByte/yugabyte-db/blob/master/licenses/POLYFORM-FREE-TRIAL-LICENSE-1.0.0.txt
 */

package com.yugabyte.yw.controllers;

import static org.hamcrest.MatcherAssert.assertThat;
import static org.hamcrest.Matchers.containsInAnyOrder;
import static org.hamcrest.Matchers.containsString;
import static org.hamcrest.Matchers.equalTo;
import static org.hamcrest.Matchers.hasSize;
import static org.hamcrest.Matchers.not;
import static org.mockito.ArgumentMatchers.any;
import static org.mockito.Mockito.doNothing;
import static org.mockito.Mockito.lenient;
import static play.mvc.Http.Status.OK;
import static play.test.Helpers.contentAsString;

import com.fasterxml.jackson.databind.JsonNode;
import com.yugabyte.yw.common.FakeDBApplication;
import com.yugabyte.yw.common.ModelFactory;
import com.yugabyte.yw.common.config.GlobalConfKeys;
import com.yugabyte.yw.models.Audit;
import com.yugabyte.yw.models.Customer;
import com.yugabyte.yw.models.TelemetryProvider;
import com.yugabyte.yw.models.Users;
import com.yugabyte.yw.models.helpers.CommonUtils;
import com.yugabyte.yw.models.helpers.TelemetryProviderServiceTest;
import com.yugabyte.yw.models.helpers.telemetry.AuthCredentials;
import com.yugabyte.yw.models.helpers.telemetry.OTLPConfig;
import com.yugabyte.yw.models.helpers.telemetry.ProviderType;
import java.util.Arrays;
import java.util.List;
import java.util.Map;
import java.util.Set;
import java.util.UUID;
import org.junit.Before;
import org.junit.Test;
import org.junit.runner.RunWith;
import org.mockito.junit.MockitoJUnitRunner;
import play.libs.Json;
import play.mvc.Result;

@RunWith(MockitoJUnitRunner.class)
public class TelemetryProviderControllerTest extends FakeDBApplication {

  private Customer customer;
  private String authToken;
  private Users user;
  private TelemetryProviderServiceTest telemetryProviderServiceTest;

  @Before
  public void setup() {
    customer = ModelFactory.testCustomer();
    user = ModelFactory.testUser(customer);
    authToken = user.createAuthToken();
    mutableConfigFactory
        .globalRuntimeConf()
        .setValue(GlobalConfKeys.dbAuditLoggingEnabled.getKey(), "true");
    mutableConfigFactory
        .globalRuntimeConf()
        .setValue(GlobalConfKeys.telemetryAllowLoki.getKey(), "true");
    mutableConfigFactory
        .globalRuntimeConf()
        .setValue(GlobalConfKeys.telemetryAllowS3.getKey(), "true");
    mutableConfigFactory
        .globalRuntimeConf()
        .setValue(GlobalConfKeys.telemetryAllowOTLP.getKey(), "true");

    doNothing().when(mockTelemetryProviderService).throwExceptionIfRuntimeFlagDisabled();
    doNothing().when(mockTelemetryProviderService).validateTelemetryProvider(any());
    // Defensive setUp stubs: each is only exercised by a subset of the tests. Declared lenient so
    // that under the shared embedded-Postgres infra (where test ordering can leave some of them
    // unused in a given run) MockitoJUnitRunner's strict-stub check does not fail. Functional
    // assertions are unaffected.
    lenient().doCallRealMethod().when(mockTelemetryProviderService).list(any(UUID.class));
    lenient().doCallRealMethod().when(mockTelemetryProviderService).list(any(Set.class));
    lenient().doCallRealMethod().when(mockTelemetryProviderService).save(any());
    lenient()
        .doCallRealMethod()
        .when(mockTelemetryProviderService)
        .checkIfExists(any(UUID.class), any(UUID.class));
    lenient().doCallRealMethod().when(mockTelemetryProviderService).getOrBadRequest(any(), any());
    lenient()
        .doCallRealMethod()
        .when(mockTelemetryProviderService)
        .getOrBadRequest(any(UUID.class));
    lenient().doCallRealMethod().when(mockTelemetryProviderService).get(any(UUID.class));
    lenient().doCallRealMethod().when(mockTelemetryProviderService).isProviderInUse(any(), any());
    lenient().doCallRealMethod().when(mockTelemetryProviderService).delete(any(UUID.class));
    doNothing()
        .when(mockTelemetryProviderService)
        .throwRuntimeFlagDisabledForExporterTypeException(any());
  }

  @Test
  public void testListTelemetryProviders() {
    TelemetryProvider provider1 =
        TelemetryProviderServiceTest.createTestProvider(customer.getUuid(), "Test1");
    TelemetryProvider provider2 =
        TelemetryProviderServiceTest.createTestProvider(customer.getUuid(), "Test2");
    provider1.generateUUID().save();
    provider2.generateUUID().save();

    Result result =
        doRequestWithAuthToken(
            "GET", "/api/customers/" + customer.getUuid() + "/telemetry_provider", authToken);
    assertThat(result.status(), equalTo(OK));
    JsonNode providersJson = Json.parse(contentAsString(result));
    List<TelemetryProvider> providers =
        Arrays.asList(Json.fromJson(providersJson, TelemetryProvider[].class));
    assertThat(providers, hasSize(2));
    assertThat(
        providers,
        containsInAnyOrder(CommonUtils.maskObject(provider1), CommonUtils.maskObject(provider2)));
  }

  private static final String OTLP_AUTH_HEADER = "Bearer otlp-header-credential";

  private TelemetryProvider otlpProviderWithAuthHeader() {
    OTLPConfig config = new OTLPConfig();
    config.setType(ProviderType.OTLP);
    config.setEndpoint("https://otlp.example.com:4317");
    config.setAuthType(AuthCredentials.AuthType.NoAuth);
    config.setHeaders(Map.of("Authorization", OTLP_AUTH_HEADER));
    TelemetryProvider provider = new TelemetryProvider();
    provider.setName("otlp");
    provider.setCustomerUUID(customer.getUuid());
    provider.setConfig(config);
    return provider;
  }

  @Test
  public void testGetAndListMaskOtlpHeaderValues() {
    TelemetryProvider provider = otlpProviderWithAuthHeader();
    provider.generateUUID().save();
    String base = "/api/customers/" + customer.getUuid() + "/telemetry_provider";

    JsonNode got =
        Json.parse(
            contentAsString(
                doRequestWithAuthToken("GET", base + "/" + provider.getUuid(), authToken)));
    JsonNode listed = Json.parse(contentAsString(doRequestWithAuthToken("GET", base, authToken)));

    for (JsonNode p : List.of(got, listed.get(0))) {
      String header = p.get("config").get("headers").get("Authorization").asText();
      assertThat(header, equalTo(CommonUtils.getMaskedValue("Authorization", OTLP_AUTH_HEADER)));
    }
  }

  @Test
  public void testCreateKeepsOtlpHeaderValuesOutOfAudit() {
    Result result =
        doRequestWithAuthTokenAndBody(
            "POST",
            "/api/customers/" + customer.getUuid() + "/telemetry_provider",
            authToken,
            Json.toJson(otlpProviderWithAuthHeader()));
    assertThat(result.status(), equalTo(OK));

    List<Audit> audits = Audit.getAll(customer.getUuid());
    assertThat(audits, hasSize(1));
    assertThat(audits.get(0).getPayload().toString(), not(containsString(OTLP_AUTH_HEADER)));
  }

  @Test
  public void testCreateTelemetryProvider() {
    TelemetryProvider provider =
        TelemetryProviderServiceTest.createTestProvider(customer.getUuid(), "Test");
    Result result =
        doRequestWithAuthTokenAndBody(
            "POST",
            "/api/customers/" + customer.getUuid() + "/telemetry_provider",
            authToken,
            Json.toJson(provider));
    assertThat(result.status(), equalTo(OK));
    JsonNode providerJson = Json.parse(contentAsString(result));
    TelemetryProvider queriedProvider = Json.fromJson(providerJson, TelemetryProvider.class);
    assertThat(queriedProvider.getName(), equalTo(provider.getName()));
    assertThat(queriedProvider.getConfig(), equalTo(provider.getConfig()));
  }

  @Test
  public void testDeleteTelemetryProvider() {
    TelemetryProvider provider =
        TelemetryProviderServiceTest.createTestProvider(customer.getUuid(), "Test");
    provider.generateUUID().save();

    Result result =
        doRequestWithAuthToken(
            "DELETE",
            "/api/customers/" + customer.getUuid() + "/telemetry_provider/" + provider.getUuid(),
            authToken);
    assertThat(result.status(), equalTo(OK));
  }
}
