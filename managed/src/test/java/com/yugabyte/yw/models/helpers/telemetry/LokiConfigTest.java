// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.models.helpers.telemetry;

import static org.junit.Assert.assertEquals;
import static org.junit.Assert.assertThrows;
import static org.junit.Assert.assertTrue;

import com.yugabyte.yw.common.PlatformServiceException;
import com.yugabyte.yw.models.helpers.TelemetryProviderService;
import com.yugabyte.yw.models.helpers.telemetry.LokiConfig.ProbeVerdict;
import okhttp3.mockwebserver.Dispatcher;
import okhttp3.mockwebserver.MockResponse;
import okhttp3.mockwebserver.MockWebServer;
import okhttp3.mockwebserver.RecordedRequest;
import org.junit.After;
import org.junit.Before;
import org.junit.Test;

public class LokiConfigTest {

  private MockWebServer server;

  @Before
  public void setUp() throws Exception {
    server = new MockWebServer();
    server.start();
  }

  @After
  public void tearDown() throws Exception {
    server.shutdown();
  }

  /** Answers the OTLP path by method, and the labels endpoint with 200. */
  private void serve(int otlpGetStatus, int otlpPostStatus) {
    server.setDispatcher(
        new Dispatcher() {
          @Override
          public MockResponse dispatch(RecordedRequest request) {
            if (TelemetryProviderService.LOKI_OTLP_LOGS_ENDPOINT.equals(request.getPath())) {
              boolean isPost = "POST".equals(request.getMethod());
              return new MockResponse().setResponseCode(isPost ? otlpPostStatus : otlpGetStatus);
            }
            return new MockResponse().setResponseCode(200);
          }
        });
  }

  private String serverEndpoint() {
    String url = server.url("/").toString();
    return url.substring(0, url.length() - 1);
  }

  private LokiConfig config(String endpoint) {
    LokiConfig config = new LokiConfig();
    config.setEndpoint(endpoint);
    config.setAuthType(AuthCredentials.AuthType.NoAuth);
    return config;
  }

  // Loki answers the empty probe POST with 422, so a non-2xx status can be healthy.
  @Test
  public void testClassifyProbeStatus() {
    assertEquals(ProbeVerdict.PATH_MISSING, LokiConfig.classifyProbeStatus(404));

    assertEquals(ProbeVerdict.AUTH_REJECTED, LokiConfig.classifyProbeStatus(401));
    assertEquals(ProbeVerdict.AUTH_REJECTED, LokiConfig.classifyProbeStatus(403));

    assertEquals(ProbeVerdict.UNHEALTHY, LokiConfig.classifyProbeStatus(429));
    assertEquals(ProbeVerdict.UNHEALTHY, LokiConfig.classifyProbeStatus(500));
    assertEquals(ProbeVerdict.UNHEALTHY, LokiConfig.classifyProbeStatus(502));
    assertEquals(ProbeVerdict.UNHEALTHY, LokiConfig.classifyProbeStatus(503));

    assertEquals(ProbeVerdict.SERVED, LokiConfig.classifyProbeStatus(200));
    assertEquals(ProbeVerdict.SERVED, LokiConfig.classifyProbeStatus(204));
    assertEquals(ProbeVerdict.SERVED, LokiConfig.classifyProbeStatus(400));
    assertEquals(ProbeVerdict.SERVED, LokiConfig.classifyProbeStatus(405));
    assertEquals(ProbeVerdict.SERVED, LokiConfig.classifyProbeStatus(415));
    assertEquals(ProbeVerdict.SERVED, LokiConfig.classifyProbeStatus(422));
  }

  // Loki 3.2+ answers a GET on the OTLP path with 404 on some starts, so the probe must POST.
  @Test
  public void testValidateConnectivityPostsEmptyPush() throws Exception {
    serve(404, 422);
    config(serverEndpoint()).validateConnectivity(null);

    RecordedRequest probe = server.takeRequest();
    assertEquals(TelemetryProviderService.LOKI_OTLP_LOGS_ENDPOINT, probe.getPath());
    assertEquals("POST", probe.getMethod());
    assertEquals("{}", probe.getBody().readUtf8());
    assertEquals("application/json", probe.getHeader("Content-Type"));
  }

  @Test
  public void testValidateConnectivityRefusesLokiWithoutOtlp() {
    serve(404, 404);
    PlatformServiceException e =
        assertThrows(
            PlatformServiceException.class,
            () -> config(serverEndpoint()).validateConnectivity(null));
    assertTrue(e.getMessage(), e.getMessage().contains("(HTTP 404)"));
  }

  @Test
  public void testValidateConnectivityRefusesProbeAuthRejection() {
    serve(405, 401);
    PlatformServiceException e =
        assertThrows(
            PlatformServiceException.class,
            () -> config(serverEndpoint()).validateConnectivity(null));
    assertTrue(e.getMessage(), e.getMessage().contains("rejected the supplied credentials"));
  }

  @Test
  public void testValidateConfigFieldsRequiresScheme() {
    PlatformServiceException e =
        assertThrows(
            PlatformServiceException.class,
            () -> config("loki.example.com:3100").validateConfigFields());
    assertTrue(e.getMessage(), e.getMessage().contains("http:// or https://"));
  }

  @Test
  public void testValidateConfigFieldsAcceptsBothSchemes() {
    LokiConfig http = config("http://loki.example.com:3100");
    http.validateConfigFields();
    assertEquals("http://loki.example.com:3100", http.getEndpoint());

    LokiConfig https = config("https://logs.example.com");
    https.validateConfigFields();
    assertEquals("https://logs.example.com", https.getEndpoint());
  }

  @Test
  public void testValidateConfigFieldsNormalizesEndpoint() {
    LokiConfig trailingSlash = config("http://loki.example.com:3100/");
    trailingSlash.validateConfigFields();
    assertEquals("http://loki.example.com:3100", trailingSlash.getEndpoint());

    LokiConfig pushPath =
        config("http://loki.example.com:3100" + TelemetryProviderService.LOKI_PUSH_ENDPOINT);
    pushPath.validateConfigFields();
    assertEquals("http://loki.example.com:3100", pushPath.getEndpoint());
  }

  // The exporter keeps a base path, so normalization must too.
  @Test
  public void testValidateConfigFieldsKeepsBasePath() {
    LokiConfig withBasePath = config("https://gateway.example.com/loki");
    withBasePath.validateConfigFields();
    assertEquals("https://gateway.example.com/loki", withBasePath.getEndpoint());
  }

  @Test
  public void testBasicAuthCredentialRemovesLineBreaks() {
    LokiConfig config = config("http://loki:3100");
    config.setAuthType(AuthCredentials.AuthType.BasicAuth);
    config.setBasicAuth(new AuthCredentials.BasicAuthCredentials("user\r\n", "pa\nss\n"));
    String withLineBreak = config.basicAuthCredential();
    config.setBasicAuth(new AuthCredentials.BasicAuthCredentials("user", "pass"));
    assertEquals(config.basicAuthCredential(), withLineBreak);
  }
}
