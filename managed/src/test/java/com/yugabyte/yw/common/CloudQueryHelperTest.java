// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.common;

import static com.yugabyte.yw.common.AssertHelper.assertErrorNodeValue;
import static com.yugabyte.yw.common.AssertHelper.assertValue;
import static org.junit.Assert.assertEquals;
import static org.junit.Assert.assertThrows;
import static org.mockito.ArgumentMatchers.*;
import static org.mockito.Mockito.never;
import static org.mockito.Mockito.times;
import static org.mockito.Mockito.verify;
import static org.mockito.Mockito.when;
import static play.mvc.Http.Status.BAD_REQUEST;

import com.fasterxml.jackson.databind.JsonNode;
import com.google.common.collect.ImmutableList;
import com.yugabyte.yw.commissioner.Common;
import com.yugabyte.yw.common.config.GlobalConfKeys;
import com.yugabyte.yw.common.config.ProviderConfKeys;
import com.yugabyte.yw.common.config.RuntimeConfGetter;
import com.yugabyte.yw.models.Customer;
import com.yugabyte.yw.models.Provider;
import com.yugabyte.yw.models.Region;
import com.yugabyte.yw.models.helpers.CloudInfoInterface;
import com.yugabyte.yw.models.helpers.provider.GCPCloudInfo;
import java.time.Duration;
import java.util.ArrayList;
import java.util.HashMap;
import java.util.List;
import java.util.Optional;
import java.util.UUID;
import org.junit.Before;
import org.junit.Test;
import org.junit.runner.RunWith;
import org.mockito.ArgumentCaptor;
import org.mockito.InjectMocks;
import org.mockito.Mock;
import org.mockito.junit.MockitoJUnitRunner;

@RunWith(MockitoJUnitRunner.class)
public class CloudQueryHelperTest extends FakeDBApplication {

  @InjectMocks CloudQueryHelper cloudQueryHelper;

  @Mock ShellProcessHandler shellProcessHandler;

  @Mock RuntimeConfGetter mockConfGetter;

  @Mock HostCloudDetector hostCloudDetector;

  private Customer defaultCustomer;
  private Provider defaultProvider;
  private Region defaultRegion;
  ArgumentCaptor<ArrayList> command;
  ArgumentCaptor<HashMap> cloudCredentials;

  private enum CommandType {
    zones,
    instance_types,
    host_info,
    machine_image
  };

  @Before
  public void beforeTest() {
    defaultCustomer = ModelFactory.testCustomer();
    defaultProvider = ModelFactory.awsProvider(defaultCustomer);
    defaultRegion = Region.create(defaultProvider, "us-west-2", "US West 2", "yb-image");
    when(mockConfGetter.getGlobalConf(eq(GlobalConfKeys.ssh2Enabled))).thenReturn(false);
    when(mockConfGetter.getGlobalConf(eq(GlobalConfKeys.devopsCommandTimeout)))
        .thenReturn(Duration.ofHours(1));
  }

  private JsonNode runCommand(UUID regionUUID, boolean mimicError, CommandType command) {
    ShellResponse response = new ShellResponse();
    if (mimicError) {
      response.message = "Unknown error occurred";
      response.code = 99;
    } else {
      response.code = 0;
      response.message = "{\"foo\": \"bar\"}";
    }
    when(shellProcessHandler.run(anyList(), any(ShellProcessContext.class))).thenReturn(response);

    switch (command) {
      case zones:
        return cloudQueryHelper.getZones(regionUUID);
      case instance_types:
        ArrayList<Region> regionList = new ArrayList<Region>();
        regionList.add(Region.get(regionUUID));
        return cloudQueryHelper.getInstanceTypes(regionList, "");
      case machine_image:
        return cloudQueryHelper.queryImage(regionUUID, "yb-image");
      default:
        when(hostCloudDetector.isHostCloud(Common.CloudType.aws)).thenReturn(true);
        return cloudQueryHelper.getCurrentHostInfo(Common.CloudType.aws);
    }
  }

  @Test
  public void testGetZonesSuccess() {
    Provider gcpProvider = ModelFactory.gcpProvider(defaultCustomer);
    Region gcpRegion = Region.create(gcpProvider, "us-west1", "Gcp US West 1", "yb-image");
    JsonNode json = runCommand(gcpRegion.getUuid(), false, CommandType.zones);
    assertValue(json, "foo", "bar");
  }

  @Test
  public void testGetZonesFailure() {
    Provider gcpProvider = ModelFactory.gcpProvider(defaultCustomer);
    Region gcpRegion = Region.create(gcpProvider, "us-west1", "Gcp US West 1", "yb-image");
    JsonNode json = runCommand(gcpRegion.getUuid(), true, CommandType.zones);
    assertErrorNodeValue(
        json, "YBCloud command query (zones) failed to execute. Unknown error occurred");
  }

  @Test
  public void testGetInstanceTypesSuccess() {
    Provider gcpProvider = ModelFactory.gcpProvider(defaultCustomer);
    Region gcpRegion = Region.create(gcpProvider, "us-west1", "Gcp US West 1", "yb-image");
    ArrayList<Region> regionList = new ArrayList<>();
    regionList.add(gcpRegion);
    JsonNode json = runCommand(gcpRegion.getUuid(), false, CommandType.instance_types);
    assertValue(json, "foo", "bar");
  }

  @Test
  public void testGetInstanceTypesFailure() {
    Provider gcpProvider = ModelFactory.gcpProvider(defaultCustomer);
    Region gcpRegion = Region.create(gcpProvider, "us-west1", "Gcp US West 1", "yb-image");
    JsonNode json = runCommand(gcpRegion.getUuid(), true, CommandType.instance_types);
    assertErrorNodeValue(
        json, "YBCloud command query (instance_types) failed to execute. Unknown error occurred");
  }

  @Test
  public void testGetHostInfoSuccess() {
    JsonNode json = runCommand(defaultRegion.getUuid(), false, CommandType.host_info);
    assertValue(json, "foo", "bar");
  }

  @Test
  public void testGetHostInfoFailure() {
    JsonNode json = runCommand(defaultRegion.getUuid(), true, CommandType.host_info);
    assertErrorNodeValue(
        json, "YBCloud command query (current-host) failed to execute. Unknown error occurred");
  }

  @Test
  public void testGetHostInfoSuccessIsCached() {
    runCommand(defaultRegion.getUuid(), false, CommandType.host_info);
    JsonNode json = cloudQueryHelper.getCurrentHostInfo(Common.CloudType.aws);
    assertValue(json, "foo", "bar");
    verify(shellProcessHandler, times(1)).run(anyList(), any(ShellProcessContext.class));
  }

  @Test
  public void testGetHostInfoFailureIsCachedForAWhile() {
    runCommand(defaultRegion.getUuid(), true, CommandType.host_info);
    JsonNode json = cloudQueryHelper.getCurrentHostInfo(Common.CloudType.aws);
    assertErrorNodeValue(
        json, "YBCloud command query (current-host) failed to execute. Unknown error occurred");
    verify(shellProcessHandler, times(1)).run(anyList(), any(ShellProcessContext.class));
  }

  @Test
  public void testGetHostInfoIsRetriedOnceAFailureExpires() {
    cloudQueryHelper.hostInfoFailureTtl = Duration.ZERO;
    // ybops reports an unreachable metadata service as a string.
    ShellResponse unreachable = new ShellResponse();
    unreachable.code = 0;
    unreachable.message = "\"Unable to auto-discover AWS provider information\"";
    when(shellProcessHandler.run(anyList(), any(ShellProcessContext.class)))
        .thenReturn(unreachable);
    when(hostCloudDetector.isHostCloud(Common.CloudType.aws)).thenReturn(true);
    assertEquals(
        "Unable to auto-discover AWS provider information",
        cloudQueryHelper.getCurrentHostInfo(Common.CloudType.aws).asText());
    JsonNode json = runCommand(defaultRegion.getUuid(), false, CommandType.host_info);
    assertValue(json, "foo", "bar");
    verify(shellProcessHandler, times(2)).run(anyList(), any(ShellProcessContext.class));
  }

  @Test
  public void testGetHostInfoOfAnotherCloudSkipsYbops() {
    // YBA does not run on GCP: asking about GCP is answered without running ybops.
    when(hostCloudDetector.isHostCloud(Common.CloudType.gcp)).thenReturn(false);
    JsonNode json = cloudQueryHelper.getCurrentHostInfo(Common.CloudType.gcp);
    assertEquals("Unable to auto-discover GCP provider information", json.asText());
    verify(shellProcessHandler, never()).run(anyList(), any(ShellProcessContext.class));
  }

  @Test
  public void testGetAzureHostIdentity() {
    when(hostCloudDetector.isHostCloud(Common.CloudType.azu)).thenReturn(true);
    List<String> command =
        mockCommand(0, "{\"client_id\": \"host-client\", \"tenant_id\": \"host-tenant\"}");
    JsonNode json = cloudQueryHelper.getAzureHostIdentity();
    assertValue(json, "client_id", "host-client");
    assertValue(json, "tenant_id", "host-tenant");
    assertEquals(
        ImmutableList.of(DevopsBase.YBCLOUD_SCRIPT, "azu", "query", "host-identity"), command);
  }

  @Test
  public void testGetAzureHostIdentityOffAzureSkipsYbops() {
    when(hostCloudDetector.isHostCloud(Common.CloudType.azu)).thenReturn(false);
    JsonNode json = cloudQueryHelper.getAzureHostIdentity();
    assertEquals("Unable to auto-discover AZU provider information", json.asText());
    verify(shellProcessHandler, never()).run(anyList(), any(ShellProcessContext.class));
  }

  private Provider gcpProvider(boolean useHostCredentials) {
    Provider provider = ModelFactory.gcpProvider(defaultCustomer);
    GCPCloudInfo cloudInfo = CloudInfoInterface.get(provider);
    cloudInfo.setUseHostCredentials(useHostCredentials);
    cloudInfo.setGceProject("project");
    return provider;
  }

  private List<String> mockCommand(int code, String message) {
    List<String> command = new ArrayList<>();
    when(shellProcessHandler.run(anyList(), any(ShellProcessContext.class)))
        .thenAnswer(
            invocation -> {
              command.addAll(invocation.getArgument(0));
              return ShellResponse.create(code, message);
            });
    return command;
  }

  @Test
  public void testGetOsLoginSshUser() {
    Provider provider = gcpProvider(true);
    when(mockConfGetter.getConfForScope(
            any(Provider.class), eq(ProviderConfKeys.gcpUseOsLoginSshUser)))
        .thenReturn(true);
    List<String> command = mockCommand(0, "{\"username\": \"sa_1234567890\"}");
    assertEquals(Optional.of("sa_1234567890"), cloudQueryHelper.getOsLoginSshUser(provider));
    assertEquals(
        ImmutableList.of(DevopsBase.YBCLOUD_SCRIPT, "gcp", "query", "os-login-user"), command);
    ArgumentCaptor<ShellProcessContext> context =
        ArgumentCaptor.forClass(ShellProcessContext.class);
    verify(shellProcessHandler).run(anyList(), context.capture());
    assertEquals("project", context.getValue().getExtraEnvVars().get("GCE_PROJECT"));
  }

  @Test
  public void testGetOsLoginSshUserIsOffByDefault() {
    Provider provider = gcpProvider(true);
    when(mockConfGetter.getConfForScope(
            any(Provider.class), eq(ProviderConfKeys.gcpUseOsLoginSshUser)))
        .thenReturn(false);
    assertEquals(Optional.empty(), cloudQueryHelper.getOsLoginSshUser(provider));
    verify(shellProcessHandler, never()).run(anyList(), any(ShellProcessContext.class));
  }

  @Test
  public void testGetOsLoginSshUserNeedsHostCredentials() {
    Provider provider = gcpProvider(false);
    assertEquals(Optional.empty(), cloudQueryHelper.getOsLoginSshUser(provider));
    CloudInfoInterface.<GCPCloudInfo>get(provider).setUseHostCredentials(null);
    assertEquals(Optional.empty(), cloudQueryHelper.getOsLoginSshUser(provider));
    verify(shellProcessHandler, never()).run(anyList(), any(ShellProcessContext.class));
  }

  @Test
  public void testGetOsLoginSshUserOfAnotherCloud() {
    assertEquals(Optional.empty(), cloudQueryHelper.getOsLoginSshUser(defaultProvider));
    verify(shellProcessHandler, never()).run(anyList(), any(ShellProcessContext.class));
  }

  @Test
  public void testGetOsLoginSshUserFailure() {
    Provider provider = gcpProvider(true);
    when(mockConfGetter.getConfForScope(
            any(Provider.class), eq(ProviderConfKeys.gcpUseOsLoginSshUser)))
        .thenReturn(true);
    mockCommand(1, "OS Login profile has no POSIX account");
    PlatformServiceException e =
        assertThrows(
            PlatformServiceException.class, () -> cloudQueryHelper.getOsLoginSshUser(provider));
    assertEquals(BAD_REQUEST, e.getHttpStatus());
    assertEquals(
        "Could not read the OS Login POSIX username of the provider's service account: YBCloud"
            + " command query (os-login-user) failed to execute. OS Login profile has no POSIX"
            + " account",
        e.getMessage());
  }

  @Test
  public void testQueryImageSuccess() {
    Provider gcpProvider = ModelFactory.gcpProvider(defaultCustomer);
    Region gcpRegion = Region.create(gcpProvider, "us-west1", "Gcp US West 1", "yb-image");
    JsonNode json = runCommand(gcpRegion.getUuid(), false, CommandType.machine_image);
    assertValue(json, "foo", "bar");
  }

  @Test
  public void testQueryImageFailure() {
    JsonNode json = runCommand(defaultRegion.getUuid(), true, CommandType.machine_image);
    assertErrorNodeValue(
        json, "YBCloud command query (image) failed to execute. Unknown error occurred");
  }
}
