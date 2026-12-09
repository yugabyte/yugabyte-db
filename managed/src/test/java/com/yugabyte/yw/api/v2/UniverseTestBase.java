// Copyright (c) YugabyteDB, Inc.
package com.yugabyte.yw.api.v2;

import static com.yugabyte.yw.common.ModelFactory.createFromConfig;
import static com.yugabyte.yw.common.ModelFactory.newProvider;
import static com.yugabyte.yw.common.TestHelper.createTempFile;
import static org.hamcrest.MatcherAssert.assertThat;
import static org.hamcrest.Matchers.anyOf;
import static org.hamcrest.Matchers.containsInAnyOrder;
import static org.hamcrest.Matchers.containsString;
import static org.hamcrest.Matchers.emptyCollectionOf;
import static org.hamcrest.Matchers.emptyString;
import static org.hamcrest.Matchers.hasEntry;
import static org.hamcrest.Matchers.is;
import static org.hamcrest.Matchers.lessThanOrEqualTo;
import static org.hamcrest.Matchers.notNullValue;
import static org.hamcrest.Matchers.nullValue;
import static org.junit.Assert.assertEquals;
import static org.junit.Assert.assertNotNull;
import static org.junit.Assert.assertTrue;
import static org.mockito.ArgumentMatchers.any;
import static org.mockito.ArgumentMatchers.anyString;
import static org.mockito.ArgumentMatchers.eq;
import static org.mockito.ArgumentMatchers.isNotNull;
import static org.mockito.Mockito.verify;
import static org.mockito.Mockito.when;

import com.yugabyte.yba.v2.client.ApiClient;
import com.yugabyte.yba.v2.client.ApiException;
import com.yugabyte.yba.v2.client.Configuration;
import com.yugabyte.yba.v2.client.api.UniverseApi;
import com.yugabyte.yba.v2.client.models.AllowedTasksOnFailure;
import com.yugabyte.yba.v2.client.models.AuditLogConfig;
import com.yugabyte.yba.v2.client.models.AvailabilityZoneGFlags;
import com.yugabyte.yba.v2.client.models.CloudSpecificInfo;
import com.yugabyte.yba.v2.client.models.ClusterAddSpec;
import com.yugabyte.yba.v2.client.models.ClusterEditSpec;
import com.yugabyte.yba.v2.client.models.ClusterGFlags;
import com.yugabyte.yba.v2.client.models.ClusterInfo;
import com.yugabyte.yba.v2.client.models.ClusterNetworkingSpec;
import com.yugabyte.yba.v2.client.models.ClusterNodeSpec;
import com.yugabyte.yba.v2.client.models.ClusterPartitionSpec;
import com.yugabyte.yba.v2.client.models.ClusterPerProcessNodeSpec;
import com.yugabyte.yba.v2.client.models.ClusterPerProviderSpec;
import com.yugabyte.yba.v2.client.models.ClusterPlacementSpec;
import com.yugabyte.yba.v2.client.models.ClusterProviderEditSpec;
import com.yugabyte.yba.v2.client.models.ClusterProviderSpec;
import com.yugabyte.yba.v2.client.models.ClusterResizeStorageSpec;
import com.yugabyte.yba.v2.client.models.ClusterSpec;
import com.yugabyte.yba.v2.client.models.ClusterSpec.ClusterTypeEnum;
import com.yugabyte.yba.v2.client.models.ClusterStorageSpec;
import com.yugabyte.yba.v2.client.models.ClusterStorageType;
import com.yugabyte.yba.v2.client.models.CommunicationPortsSpec;
import com.yugabyte.yba.v2.client.models.EncryptionAtRestInfo;
import com.yugabyte.yba.v2.client.models.EncryptionAtRestSpec;
import com.yugabyte.yba.v2.client.models.EncryptionInTransitSpec;
import com.yugabyte.yba.v2.client.models.ExposingServiceState;
import com.yugabyte.yba.v2.client.models.K8SNodeResourceSpec;
import com.yugabyte.yba.v2.client.models.NodeDetails;
import com.yugabyte.yba.v2.client.models.NodeProxyConfig;
import com.yugabyte.yba.v2.client.models.PerProviderResizeNodesSpec;
import com.yugabyte.yba.v2.client.models.PlacementAZ;
import com.yugabyte.yba.v2.client.models.PlacementCloud;
import com.yugabyte.yba.v2.client.models.PlacementRegion;
import com.yugabyte.yba.v2.client.models.ProviderNodeSpec;
import com.yugabyte.yba.v2.client.models.ProviderRootNodesSpec;
import com.yugabyte.yba.v2.client.models.QueryLogConfig;
import com.yugabyte.yba.v2.client.models.ResizeProviderNodeSpec;
import com.yugabyte.yba.v2.client.models.ResizeProviderRootNodesSpec;
import com.yugabyte.yba.v2.client.models.UniverseCreateSpec;
import com.yugabyte.yba.v2.client.models.UniverseCreateSpec.ArchEnum;
import com.yugabyte.yba.v2.client.models.UniverseEditSpec;
import com.yugabyte.yba.v2.client.models.UniverseInfo;
import com.yugabyte.yba.v2.client.models.UniverseLogsExporterConfig;
import com.yugabyte.yba.v2.client.models.UniverseNetworkingSpec;
import com.yugabyte.yba.v2.client.models.UniverseQueryLogsExporterConfig;
import com.yugabyte.yba.v2.client.models.UniverseResourceDetails;
import com.yugabyte.yba.v2.client.models.UniverseSettings;
import com.yugabyte.yba.v2.client.models.UniverseSpec;
import com.yugabyte.yba.v2.client.models.User;
import com.yugabyte.yba.v2.client.models.UserInfo;
import com.yugabyte.yba.v2.client.models.UserSpec;
import com.yugabyte.yba.v2.client.models.XClusterInfo;
import com.yugabyte.yba.v2.client.models.YBATask;
import com.yugabyte.yba.v2.client.models.YCQLAuditConfig;
import com.yugabyte.yba.v2.client.models.YCQLSpec;
import com.yugabyte.yba.v2.client.models.YSQLAuditConfig;
import com.yugabyte.yba.v2.client.models.YSQLQueryLogConfig;
import com.yugabyte.yba.v2.client.models.YSQLSpec;
import com.yugabyte.yba.v2.client.models.YbSoftwareDetails;
import com.yugabyte.yw.cloud.PublicCloudConstants;
import com.yugabyte.yw.cloud.PublicCloudConstants.Architecture;
import com.yugabyte.yw.cloud.UniverseResourceDetails.Context;
import com.yugabyte.yw.commissioner.Common.CloudType;
import com.yugabyte.yw.commissioner.tasks.UniverseTaskBase;
import com.yugabyte.yw.commissioner.tasks.UniverseTaskBase.AllowedTasks;
import com.yugabyte.yw.commissioner.tasks.UniverseTaskBase.ServerType;
import com.yugabyte.yw.common.ApiUtils;
import com.yugabyte.yw.common.FakeDBApplication;
import com.yugabyte.yw.common.PlacementInfoUtil;
import com.yugabyte.yw.common.TestHelper;
import com.yugabyte.yw.common.certmgmt.CertConfigType;
import com.yugabyte.yw.common.config.GlobalConfKeys;
import com.yugabyte.yw.common.config.impl.SettableRuntimeConfigFactory;
import com.yugabyte.yw.common.gflags.SpecificGFlags;
import com.yugabyte.yw.common.kms.util.EncryptionAtRestUtil;
import com.yugabyte.yw.controllers.UniverseControllerTestBase;
import com.yugabyte.yw.forms.AllowedUniverseTasksResp;
import com.yugabyte.yw.forms.EncryptionAtRestConfig;
import com.yugabyte.yw.forms.HierarchicalNodesSpec;
import com.yugabyte.yw.forms.UniverseConfigureTaskParams;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams.Cluster;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams.ClusterType;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams.PerProcessDetails;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams.PrevYBSoftwareConfig;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams.ProviderSpecification;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams.UserIntent;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams.UserIntentOverrides;
import com.yugabyte.yw.forms.UniverseTaskParams.CommunicationPorts;
import com.yugabyte.yw.models.AccessKey;
import com.yugabyte.yw.models.AvailabilityZone;
import com.yugabyte.yw.models.CertificateInfo;
import com.yugabyte.yw.models.ImageBundle;
import com.yugabyte.yw.models.ImageBundleDetails;
import com.yugabyte.yw.models.Provider;
import com.yugabyte.yw.models.Region;
import com.yugabyte.yw.models.Universe;
import com.yugabyte.yw.models.Users;
import com.yugabyte.yw.models.helpers.DeviceInfo;
import com.yugabyte.yw.models.helpers.ProxyConfig;
import com.yugabyte.yw.models.helpers.TaskType;
import java.io.IOException;
import java.security.NoSuchAlgorithmException;
import java.time.OffsetDateTime;
import java.time.ZoneOffset;
import java.time.temporal.ChronoUnit;
import java.util.ArrayList;
import java.util.Date;
import java.util.HashMap;
import java.util.List;
import java.util.Map;
import java.util.Optional;
import java.util.Set;
import java.util.UUID;
import java.util.concurrent.atomic.AtomicInteger;
import java.util.function.Consumer;
import java.util.stream.Collectors;
import lombok.extern.slf4j.Slf4j;
import org.apache.commons.collections4.CollectionUtils;
import org.apache.commons.lang3.StringUtils;
import org.junit.Before;
import org.junit.Rule;
import org.junit.rules.TestName;
import org.mockito.ArgumentCaptor;

@Slf4j
public class UniverseTestBase extends UniverseControllerTestBase {

  protected UUID providerUuid;
  protected UUID universeUuid;
  protected UUID rootCA;
  protected UUID clientRootCA;
  protected SettableRuntimeConfigFactory settableRuntimeConfigFactory;
  protected String rootCAContents =
      "-----BEGIN CERTIFICATE-----\n"
          + "MIIDEjCCAfqgAwIBAgIUEdzNoxkMLrZCku6H1jQ4pUgPtpQwDQYJKoZIhvcNAQEL\n"
          + "BQAwLzERMA8GA1UECgwIWXVnYWJ5dGUxGjAYBgNVBAMMEUNBIGZvciBZdWdhYnl0\n"
          + "ZURCMB4XDTIwMTIyMzA3MjU1MVoXDTIxMDEyMjA3MjU1MVowLzERMA8GA1UECgwI\n"
          + "WXVnYWJ5dGUxGjAYBgNVBAMMEUNBIGZvciBZdWdhYnl0ZURCMIIBIjANBgkqhkiG\n"
          + "9w0BAQEFAAOCAQ8AMIIBCgKCAQEAuLPcCR1KpVSs3B2515xNAR8ntfhOM5JjLl6Y\n"
          + "WjqoyRQ4wiOg5fGQpvjsearpIntr5t6uMevpzkDMYY4U21KbIW8Vvg/kXiASKMmM\n"
          + "W4ToH3Q0NfgLUNb5zJ8df3J2JZ5CgGSpipL8VPWsuSZvrqL7V77n+ndjMTUBNf57\n"
          + "eW4VjzYq+YQhyloOlXtlfWT6WaAsoaVOlbU0GK4dE2rdeo78p2mS2wQZSBDXovpp\n"
          + "0TX4zhT6LsJaRBZe49GE4SMkxz74alK1ezRvFcrPiNKr5NOYYG9DUUqFHWg47Bmw\n"
          + "KbiZ5dLdyxgWRDbanwl2hOMfExiJhHE7pqgr8XcizCiYuUzlDwIDAQABoyYwJDAO\n"
          + "BgNVHQ8BAf8EBAMCAuQwEgYDVR0TAQH/BAgwBgEB/wIBATANBgkqhkiG9w0BAQsF\n"
          + "AAOCAQEAVI3NTJVNX4XTcVAxXXGumqCbKu9CCLhXxaJb+J8YgmMQ+s9lpmBuC1eB\n"
          + "38YFdSEG9dKXZukdQcvpgf4ryehtvpmk03s/zxNXC5237faQQqejPX5nm3o35E3I\n"
          + "ZQqN3h+mzccPaUvCaIlvYBclUAt4VrVt/W66kLFPsfUqNKVxm3B56VaZuQL1ZTwG\n"
          + "mrIYBoaVT/SmEeIX9PNjlTpprDN/oE25fOkOxwHyI9ydVFkMCpBNRv+NisQN9c+R\n"
          + "/SBXfs+07aqFgrGTte6/I4VZ/6vz2cWMwZU+TUg/u0fc0Y9RzOuJrZBV2qPAtiEP\n"
          + "YvtLjmJF//b3rsty6NFIonSVgq6Nqw==\n"
          + "-----END CERTIFICATE-----\n";
  protected String clientRootCAContents =
      "-----BEGIN CERTIFICATE-----\n"
          + "MIIDAjCCAeqgAwIBAgIGAXVCiJ4gMA0GCSqGSIb3DQEBCwUAMC4xFjAUBgNVBAMM\n"
          + "DXliLWFkbWluLXRlc3QxFDASBgNVBAoMC2V4YW1wbGUuY29tMB4XDTIwMTAxOTIw\n"
          + "MjQxMVoXDTIxMTAxOTIwMjQxMVowLjEWMBQGA1UEAwwNeWItYWRtaW4tdGVzdDEU\n"
          + "MBIGA1UECgwLZXhhbXBsZS5jb20wggEiMA0GCSqGSIb3DQEBAQUAA4IBDwAwggEK\n"
          + "AoIBAQCw8Mk+/MK0mP67ZEKL7cGyTzggau57MzTApveLfGF1Snln/Y7wGzgbskaM\n"
          + "0udz46es9HdaC/jT+PzMAAD9MCtAe5YYSL2+lmWT+WHdeJWF4XC/AVkjqj81N6OS\n"
          + "Uxio6ww0S9cAoDmF3gZlmkRwQcsruiZ1nVyQ7l+5CerQ02JwYBIYolUu/1qMruDD\n"
          + "pLsJ9LPWXPw2JsgYWyuEB5W1xEPDl6+QLTEVCFc9oN6wJOJgf0Y6OQODBrDRxddT\n"
          + "8h0mgJ6yzmkerR8VA0bknPQFeruWNJ/4PKDO9Itk5MmmYU/olvT5zMJ79K8RSvhN\n"
          + "+3gO8N7tcswaRP7HbEUmuVTtjFDlAgMBAAGjJjAkMBIGA1UdEwEB/wQIMAYBAf8C\n"
          + "AQEwDgYDVR0PAQH/BAQDAgLkMA0GCSqGSIb3DQEBCwUAA4IBAQCB10NLTyuqSD8/\n"
          + "HmbkdmH7TM1q0V/2qfrNQW86ywVKNHlKaZp9YlAtBcY5SJK37DJJH0yKM3GYk/ee\n"
          + "4aI566aj65gQn+wte9QfqzeotfVLQ4ZlhhOjDVRqSJVUdiW7yejHQLnqexdOpPQS\n"
          + "vwi73Fz0zGNxqnNjSNtka1rmduGwP0fiU3WKtHJiPL9CQFtRKdIlskKUlXg+WulM\n"
          + "x9yw5oa6xpsbCzSoS31fxYg71KAxVvKJYumdKV3ElGU/+AK1y4loyHv/kPp+59fF\n"
          + "9Q8gq/A6vGFjoZtVuuKUlasbMocle4Y9/nVxqIxWtc+aZ8mmP//J5oVXyzPs56dM\n"
          + "E1pTE1HS\n"
          + "-----END CERTIFICATE-----\n";
  @Rule public TestName testname = new TestName();

  protected void setNewUIEnabled() {
    when(mockRuntimeConfig.getBoolean(GlobalConfKeys.editUniverseV2UiEnabled.getKey()))
        .thenReturn(true);
  }

  protected UUID setupUniverse(boolean multicloud) throws ApiException, IOException {
    UniverseCreateSpec universeCreateSpec =
        multicloud ? getUniverseCreateSpecV2Multicloud() : getUniverseCreateSpecV2();
    return setupUniverse(universeCreateSpec, null);
  }

  protected UUID setupGeoPartitionedUniverse(boolean multicloud) throws ApiException, IOException {
    return setupUniverse(getUniverseCreateSpecV2Geo(multicloud), null);
  }

  protected UUID setupUniverse(
      UniverseCreateSpec universeCreateSpec, Consumer<UniverseDefinitionTaskParams> paramsCallback)
      throws ApiException, IOException {
    UniverseApi api = new UniverseApi();
    UUID fakeTaskUUID = FakeDBApplication.buildTaskInfo(null, TaskType.CreateUniverse);
    when(mockCommissioner.submit(any(TaskType.class), any(UniverseConfigureTaskParams.class)))
        .thenReturn(fakeTaskUUID);
    when(mockRuntimeConfig.getInt("yb.universe.otel_collector_metrics_port")).thenReturn(8889);
    when(mockGFlagsValidation.getGFlagDetails(anyString(), anyString(), anyString()))
        .thenReturn(Optional.empty());

    YBATask createTask = api.createUniverse(customer.getUuid(), universeCreateSpec);
    if (paramsCallback != null) {
      ArgumentCaptor<UniverseDefinitionTaskParams> v1CreateParamsCapture =
          ArgumentCaptor.forClass(UniverseDefinitionTaskParams.class);
      verify(mockCommissioner).submit(eq(TaskType.CreateUniverse), v1CreateParamsCapture.capture());
      UniverseDefinitionTaskParams v1CreateParams = v1CreateParamsCapture.getValue();
      paramsCallback.accept(v1CreateParams);
    }
    return createTask.getResourceUuid();
  }

  @Before
  public void setUpV2Client() throws NoSuchAlgorithmException, IOException, ApiException {
    settableRuntimeConfigFactory = app.injector().instanceOf(SettableRuntimeConfigFactory.class);
    ApiClient v2ApiClient = Configuration.getDefaultApiClient();
    String basePath = String.format("http://localhost:%d/api/v2", port);
    v2ApiClient = v2ApiClient.setBasePath(basePath).addDefaultHeader("X-AUTH-TOKEN", authToken);
    Configuration.setDefaultApiClient(v2ApiClient);
    setupProvider(CloudType.aws);
    setupCerts();
  }

  protected void setupProvider(CloudType cloudType) {
    Provider provider = newProvider(customer, cloudType);
    if (cloudType == CloudType.kubernetes) {
      provider.setConfigMap(Map.of("KUBECONFIG", "foo"));
      provider.save();
    }
    providerUuid = provider.getUuid();
    // add 3 regions with 3 zones in each region
    Region region1 = Region.create(provider, "us-west-1", "us-west-1", "yb-image-1");
    AvailabilityZone.createOrThrow(region1, "r1-az-1", "R1 AZ 1", "subnet-1");
    AvailabilityZone.createOrThrow(region1, "r1-az-2", "R1 AZ 2", "subnet-2");
    AvailabilityZone.createOrThrow(region1, "r1-az-3", "R1 AZ 3", "subnet-3");
    Region region2 = Region.create(provider, "us-west-2", "us-west-2", "yb-image-2");
    AvailabilityZone.createOrThrow(region2, "r2-az-1", "R2 AZ 1", "subnet-1");
    AvailabilityZone.createOrThrow(region2, "r2-az-2", "R2 AZ 2", "subnet-2");
    AvailabilityZone.createOrThrow(region2, "r2-az-3", "R2 AZ 3", "subnet-3");
    Region region3 = Region.create(provider, "us-west-3", "us-west-3", "yb-image-3");
    AvailabilityZone.createOrThrow(region3, "r3-az-1", "R3 AZ 1", "subnet-1");
    AvailabilityZone.createOrThrow(region3, "r3-az-2", "R3 AZ 2", "subnet-2");
    AvailabilityZone.createOrThrow(region3, "r3-az-3", "R3 AZ 3", "subnet-3");
    // add image bundle to provider
    ImageBundleDetails imageDetails = new ImageBundleDetails();
    imageDetails.setArch(Architecture.aarch64);
    imageDetails.setGlobalYbImage("yb-image-global");
    ImageBundle.create(provider, "centos-image-ami", imageDetails, true);
    // add access keys to provider (TODO?)
  }

  protected void setupCerts() throws NoSuchAlgorithmException, IOException {
    String tmpPath = TestHelper.TMP_PATH + "/" + testname.getMethodName();
    createTempFile(tmpPath, "universe_management_api_controller_test_ca.crt", rootCAContents);
    rootCA = UUID.randomUUID();
    CertificateInfo.create(
        rootCA,
        customer.getUuid(),
        "test1",
        new Date(),
        new Date(),
        "privateKey",
        tmpPath + "/universe_management_api_controller_test_ca.crt",
        CertConfigType.SelfSigned);
    createTempFile(
        tmpPath, "universe_management_api_controller_test_client_ca.crt", clientRootCAContents);
    clientRootCA = UUID.randomUUID();
    CertificateInfo.create(
        clientRootCA,
        customer.getUuid(),
        "test2",
        new Date(),
        new Date(),
        "privateKey",
        tmpPath + "/universe_management_api_controller_test_client_ca.crt",
        CertConfigType.SelfSigned);
  }

  protected AvailabilityZoneGFlags createAZGFlags(String azCode) {
    AvailabilityZoneGFlags azGFlags = new AvailabilityZoneGFlags();
    azGFlags.setMaster(
        Map.of(azCode + "mflag1", azCode + "mval1", azCode + "mflag2", azCode + "mval2"));
    azGFlags.setTserver(
        Map.of(azCode + "tflag1", azCode + "tval1", azCode + "tflag2", azCode + "tval2"));
    return azGFlags;
  }

  protected ClusterGFlags createPrimaryClusterGFlags() {
    ClusterGFlags primaryGflags = new ClusterGFlags();
    primaryGflags.setMaster(Map.of("mflag1", "mval1", "mflag2", "mval2"));
    primaryGflags.setTserver(Map.of("tflag1", "tval1", "tflag2", "tval2"));
    Region.getByProvider(providerUuid)
        .get(0)
        .getZones()
        .forEach(
            z -> {
              primaryGflags.putAzGflagsItem(z.getUuid().toString(), createAZGFlags(z.getCode()));
            });
    return primaryGflags;
  }

  protected AuditLogConfig createPrimaryAuditLogConfig() {
    AuditLogConfig auditLogConfig = new AuditLogConfig();
    return auditLogConfig;
  }

  protected QueryLogConfig createPrimaryQueryLogConfig() {
    QueryLogConfig queryLogConfig = new QueryLogConfig();
    return queryLogConfig;
  }

  protected PlacementRegion getOrCreatePlacementRegion(
      PlacementCloud placementCloud, Region region) {
    PlacementRegion placementRegion = null;
    if (placementCloud.getRegionList() == null) {
      placementCloud.setRegionList(new ArrayList<>());
    }
    Optional<PlacementRegion> optPlacementRegion =
        placementCloud.getRegionList().stream()
            .filter(r -> r.getUuid().equals(region.getUuid()))
            .findAny();
    if (optPlacementRegion.isEmpty()) {
      placementRegion =
          new PlacementRegion()
              .code(region.getCode())
              .name(region.getName())
              .uuid(region.getUuid());
      placementCloud.addRegionListItem(placementRegion);
    } else {
      placementRegion = optPlacementRegion.get();
    }
    return placementRegion;
  }

  protected PlacementAZ getOrCreatePlacementAz(
      PlacementRegion placementRegion, AvailabilityZone zone) {
    PlacementAZ placementAZ = null;
    if (placementRegion.getAzList() == null) {
      placementRegion.setAzList(new ArrayList<>());
    }
    Optional<PlacementAZ> optPlacementAz =
        placementRegion.getAzList().stream()
            .filter(z -> z.getUuid().equals(zone.getUuid()))
            .findAny();
    if (optPlacementAz.isEmpty()) {
      placementAZ =
          new PlacementAZ()
              .uuid(zone.getUuid())
              .name(zone.getName())
              .subnet(zone.getSubnet())
              .secondarySubnet(zone.getSecondarySubnet())
              .leaderAffinity(true);
      placementRegion.addAzListItem(placementAZ);
    } else {
      placementAZ = optPlacementAz.get();
    }
    return placementAZ;
  }

  /**
   * Creates a second provider that is a copy of the current one: same cloud type (so same cloud
   * code), regions and zone codes. A multiprovider placement using both has the same
   * cloud:region:zone twice, which the master rejects.
   */
  protected Provider createDuplicateProvider() {
    Provider original = Provider.getOrBadRequest(providerUuid);
    Provider duplicate =
        newProvider(customer, original.getCloudCode(), original.getName() + "-duplicate");
    for (Region region : Region.getByProvider(providerUuid)) {
      Region regionCopy =
          Region.create(duplicate, region.getCode(), region.getName(), "yb-image-1");
      for (AvailabilityZone az : AvailabilityZone.getAZsForRegion(region.getUuid())) {
        AvailabilityZone.createOrThrow(regionCopy, az.getCode(), az.getName(), az.getSubnet());
      }
    }
    ImageBundleDetails imageDetails = new ImageBundleDetails();
    imageDetails.setArch(Architecture.aarch64);
    imageDetails.setGlobalYbImage("yb-image-global");
    ImageBundle.create(duplicate, "centos-image-ami-duplicate", imageDetails, true);
    return duplicate;
  }

  // A GCP provider with a default image bundle, an access key ("gcp-2-key"), a default instance
  // type (ApiUtils.UTIL_INST_TYPE) and a default storage type (Persistent), none of them in use by
  // the universe.
  protected Provider createProviderWithDefaults() {
    Provider provider = newProvider(customer, CloudType.gcp, "gcp-2");
    Region region = Region.create(provider, "us-central1", "us-central1", "yb-image");
    AvailabilityZone.createOrThrow(region, "gcp-az-1", "GCP AZ 1", "subnet-1");
    ImageBundleDetails imageDetails = new ImageBundleDetails();
    imageDetails.setArch(Architecture.aarch64);
    imageDetails.setGlobalYbImage("yb-image-global");
    ImageBundle.create(provider, "centos-image", imageDetails, true);
    AccessKey.create(provider.getUuid(), "gcp-2-key", new AccessKey.KeyInfo());
    when(mockRuntimeConfig.getString("yb.gcp.default_instance_type"))
        .thenReturn(ApiUtils.UTIL_INST_TYPE);
    when(mockRuntimeConfig.getString("yb.gcp.storage.default_storage_type"))
        .thenReturn(PublicCloudConstants.StorageType.Persistent.name());
    return provider;
  }

  protected static void assertFilledWithDefaults(ProviderSpecification spec, Provider provider) {
    assertThat(spec.getAccessKeyCode(), is("gcp-2-key"));
    assertThat(
        spec.getImageBundleUUID(), is(ImageBundle.getAll(provider.getUuid()).get(0).getUuid()));
    HierarchicalNodesSpec.NodeSpec tserverSpec = spec.getNodesSpecs().getTserverSpecification();
    assertThat(tserverSpec.getInstanceType(), is(ApiUtils.UTIL_INST_TYPE));
    DeviceInfo deviceInfo = tserverSpec.getDeviceInfo();
    assertThat(deviceInfo.volumeSize, is(100));
    assertThat(deviceInfo.numVolumes, is(1));
    assertThat(deviceInfo.storageType, is(PublicCloudConstants.StorageType.Persistent));
  }

  protected ClusterPerProviderSpec perProviderSpecFor(
      ClusterPerProviderSpec template, Provider provider) {
    return new ClusterPerProviderSpec()
        .provider(provider.getUuid())
        .imageBundleUuid(ImageBundle.getAll(provider.getUuid()).get(0).getUuid())
        .accessKeyCode(template.getAccessKeyCode())
        .networkingSpec(template.getNetworkingSpec())
        .instanceTags(template.getInstanceTags())
        .nodesSpecs(template.getNodesSpecs());
  }

  /**
   * Geo partitions as in {@link #getUniverseCreateSpecV2Geo}, except that the second one is placed
   * in the duplicate provider: in the same region as the first partition if {@code overlap} (so the
   * zones are duplicated), otherwise in the next one.
   */
  protected List<ClusterPartitionSpec> geoPartitionsWithDuplicateProvider(
      Provider duplicate, boolean overlap) {
    List<ClusterPartitionSpec> partitions = new ArrayList<>();
    for (int i = 0; i < 3; i++) {
      UUID provider = i == 1 ? duplicate.getUuid() : providerUuid;
      int regionIdx = i == 1 && overlap ? 0 : i;
      int rf = i == 0 ? 5 : 3;
      ClusterPartitionSpec partition = new ClusterPartitionSpec();
      partition.setName("geo" + i);
      partition.setDefaultPartition(i == 0);
      partition.setTablespaceName("tablespace" + i);
      partition.setReplicationFactor(rf);
      partition.setPlacement(
          new ClusterPlacementSpec()
              .cloudList(List.of(placementFromProvider(provider, regionIdx, 5 + i, rf))));
      partitions.add(partition);
    }
    return partitions;
  }

  /** A multiprovider create spec whose first and second geo partitions share cloud and zones. */
  protected UniverseCreateSpec getUniverseCreateSpecV2DuplicateZones(Provider duplicate) {
    UniverseCreateSpec universeCreateSpec = getUniverseCreateSpecV2Geo(true);
    ClusterSpec clusterSpec = universeCreateSpec.getSpec().getClusters().get(0);
    clusterSpec.addProviderSpecsItem(
        perProviderSpecFor(clusterSpec.getProviderSpecs().get(0), duplicate));
    clusterSpec.setPartitionsSpec(geoPartitionsWithDuplicateProvider(duplicate, true));
    return universeCreateSpec;
  }

  protected void assertDuplicateZoneRejected(ApiException e) {
    assertEquals(400, e.getCode());
    Region region = Region.getByProvider(providerUuid).get(0);
    assertThat(e.getResponseBody(), containsString("Found duplicate zone: "));
    assertThat(
        e.getResponseBody(),
        containsString(
            String.format(
                "in region %s in cloud %s", region.getCode(), region.getProvider().getCode())));
  }

  // Place nodes evenly across zones of first region
  protected PlacementCloud placementFromProvider(int numNodesToPlace, int rfTotal) {
    return placementFromProvider(0, numNodesToPlace, rfTotal);
  }

  // Place nodes evenly across zones of regionIdx region
  protected PlacementCloud placementFromProvider(int regionIdx, int numNodesToPlace, int rfTotal) {
    return placementFromProvider(providerUuid, regionIdx, numNodesToPlace, rfTotal);
  }

  protected PlacementCloud placementFromProvider(
      UUID providerUuid, int regionIdx, int numNodesToPlace, int rfTotal) {
    Provider provider = Provider.get(customer.getUuid(), providerUuid);
    PlacementCloud placementCloud =
        new PlacementCloud().uuid(providerUuid).code(provider.getCode());
    Region region = Region.getByProvider(providerUuid).get(regionIdx);
    PlacementRegion pr = getOrCreatePlacementRegion(placementCloud, region);
    int numPlacedNodes = 0;
    int rf = 0;
    while (numPlacedNodes < numNodesToPlace) {
      List<AvailabilityZone> zones = AvailabilityZone.getAZsForRegion(region.getUuid());
      for (AvailabilityZone zone : zones) {
        PlacementAZ pAz = getOrCreatePlacementAz(pr, zone);
        int numNodesInAz = pAz.getNumNodesInAz() != null ? pAz.getNumNodesInAz() : 0;
        pAz.numNodesInAz(numNodesInAz + 1);
        if (rf < rfTotal) {
          // increment rf in this az
          int currRf = pAz.getReplicationFactor() != null ? pAz.getReplicationFactor() : 0;
          pAz.setReplicationFactor(currRf + 1);
          rf++;
        }
        numPlacedNodes++;
        if (numPlacedNodes >= numNodesToPlace) {
          break;
        }
      }
    }
    return placementCloud;
  }

  protected UniverseCreateSpec getUniverseCreateSpecV2() {
    return getUniverseCreateSpecV2(false);
  }

  protected UniverseCreateSpec getUniverseCreateSpecV2Multicloud() {
    return getUniverseCreateSpecV2Geo(true);
  }

  protected UniverseCreateSpec getUniverseCreateSpecV2(boolean multicloud) {
    UniverseCreateSpec universeCreateSpec = new UniverseCreateSpec();
    universeCreateSpec.arch(ArchEnum.AARCH64);
    UniverseSpec universeSpec = new UniverseSpec();
    universeCreateSpec.spec(universeSpec);
    universeSpec.name("Test-V2-Universe");
    universeSpec.setYbSoftwareVersion("2.20.0.0-b123");
    universeSpec.setUseTimeSync(true);
    universeSpec.ysql(
        new YSQLSpec()
            .enable(true)
            .enableAuth(true)
            .password("ysqlPassword#1")
            .enableConnectionPooling(false));
    universeSpec.ycql(new YCQLSpec().enable(true).enableAuth(true).password("ycqlPassword#1"));
    universeSpec.networkingSpec(
        new UniverseNetworkingSpec()
            .assignPublicIp(true)
            .assignStaticPublicIp(true)
            .enableIpv6(false)
            .communicationPorts(
                new CommunicationPortsSpec().masterHttpPort(1234).tserverHttpPort(5678)));
    EncryptionAtRestSpec ear = new EncryptionAtRestSpec().kmsConfigUuid(UUID.randomUUID());
    universeSpec.encryptionAtRestSpec(ear);
    EncryptionInTransitSpec eit = new EncryptionInTransitSpec();
    eit.enableNodeToNodeEncrypt(true)
        .enableClientToNodeEncrypt(true)
        .rootCa(rootCA)
        .clientRootCa(clientRootCA);
    universeSpec.encryptionInTransitSpec(eit);
    ClusterSpec primaryClusterSpec = new ClusterSpec();
    ClusterPerProviderSpec perProviderSpec = new ClusterPerProviderSpec();
    primaryClusterSpec.setClusterType(ClusterTypeEnum.PRIMARY);
    primaryClusterSpec.setNumNodes(6);
    ClusterStorageSpec storageSpec =
        new ClusterStorageSpec()
            .volumeSize(54321)
            .numVolumes(2)
            .storageType(ClusterStorageType.GP2);
    ClusterNodeSpec primaryNodeSpec = new ClusterNodeSpec();
    primaryNodeSpec.instanceType(ApiUtils.UTIL_INST_TYPE).setStorageSpec(storageSpec);
    NodeProxyConfig proxy = new NodeProxyConfig().httpProxy("http://proxy:1234");
    if (multicloud) {
      ProviderNodeSpec tserverSpec =
          new ProviderNodeSpec()
              .instanceType(ApiUtils.UTIL_INST_TYPE)
              .storageSpec(storageSpec)
              .backupProxyConfig(proxy);
      perProviderSpec.nodesSpecs(new ProviderRootNodesSpec().tserverSpecification(tserverSpec));
    } else {
      primaryClusterSpec.setNodeSpec(primaryNodeSpec);
      primaryClusterSpec.setInstanceTags(Map.of("itag1", "ival1", "itag2", "ival2"));
    }
    primaryClusterSpec.setReplicationFactor(5);
    primaryClusterSpec.setUseSpotInstance(true);
    PlacementCloud placementCloud =
        placementFromProvider(
            primaryClusterSpec.getNumNodes(), primaryClusterSpec.getReplicationFactor());
    AtomicInteger prio = new AtomicInteger();
    for (PlacementRegion placementRegion : placementCloud.getRegionList()) {
      for (PlacementAZ placementAZ : placementRegion.getAzList()) {
        placementAZ.setLeaderPreference(prio.incrementAndGet());
      }
    }
    primaryClusterSpec.setPlacementSpec(
        new ClusterPlacementSpec().cloudList(List.of(placementCloud)));
    ClusterNetworkingSpec clusterNetworkingSpec =
        new ClusterNetworkingSpec()
            .enableLb(true)
            .enableExposingService(ExposingServiceState.EXPOSED);
    if (multicloud) {
      perProviderSpec
          .provider(providerUuid)
          .imageBundleUuid(ImageBundle.getAll(providerUuid).get(0).getUuid())
          .accessKeyCode(ApiUtils.DEFAULT_ACCESS_KEY_CODE)
          .networkingSpec(clusterNetworkingSpec)
          .instanceTags(Map.of("itag1", "ival1", "itag2", "ival2"));
      primaryClusterSpec.addProviderSpecsItem(perProviderSpec);
    } else {
      ClusterProviderSpec providerSpec = new ClusterProviderSpec();
      providerSpec.setProvider(providerUuid);
      providerSpec.setRegionList(List.of(Region.getByProvider(providerUuid).get(0).getUuid()));
      providerSpec.setImageBundleUuid(ImageBundle.getAll(providerUuid).get(0).getUuid());
      providerSpec.setAccessKeyCode(ApiUtils.DEFAULT_ACCESS_KEY_CODE);
      primaryClusterSpec.setProviderSpec(providerSpec);
      primaryClusterSpec.setNetworkingSpec(clusterNetworkingSpec.proxyConfig(proxy));
    }
    primaryClusterSpec.setGflags(createPrimaryClusterGFlags());
    primaryClusterSpec.setAuditLogConfig(createPrimaryAuditLogConfig());
    primaryClusterSpec.setQueryLogConfig(createPrimaryQueryLogConfig());
    universeSpec.addClustersItem(primaryClusterSpec);
    return universeCreateSpec;
  }

  protected UniverseCreateSpec getUniverseCreateSpecV2Geo(boolean multicloud) {
    UniverseCreateSpec universeCreateSpec = getUniverseCreateSpecV2(multicloud);
    universeCreateSpec.getSpec().name("Test-V2-Universe-Geo");
    ClusterSpec clusterSpec = universeCreateSpec.getSpec().getClusters().get(0);
    clusterSpec.setPlacementSpec(null);
    List<ClusterPartitionSpec> geoPartitionSpecList = new ArrayList<>();
    int numNodes = 0;
    for (int i = 0; i < 3; i++) {
      ClusterPartitionSpec geoPartitionSpec = new ClusterPartitionSpec();
      geoPartitionSpec.setName("geo" + i);
      geoPartitionSpec.setDefaultPartition(i == 0);
      geoPartitionSpec.setTablespaceName("tablespace" + i);
      int numNodesInGeo = 5 + i;
      int rf = i == 0 ? clusterSpec.getReplicationFactor() : 3;
      PlacementCloud placementCloud = placementFromProvider(i, numNodesInGeo, rf);
      geoPartitionSpec.setPlacement(new ClusterPlacementSpec().cloudList(List.of(placementCloud)));
      geoPartitionSpec.setReplicationFactor(rf);
      numNodes += numNodesInGeo;
      geoPartitionSpecList.add(geoPartitionSpec);
    }
    clusterSpec.setNumNodes(numNodes);
    clusterSpec.setPartitionsSpec(geoPartitionSpecList);
    return universeCreateSpec;
  }

  protected UniverseCreateSpec getUniverseCreateSpecV2Dedicated() {
    UniverseCreateSpec universeCreateSpec = getUniverseCreateSpecV2();
    ClusterSpec clusterSpec = universeCreateSpec.getSpec().getClusters().get(0);
    clusterSpec.getNodeSpec().dedicatedNodes(true);
    clusterSpec
        .getNodeSpec()
        .master(
            new ClusterPerProcessNodeSpec()
                .instanceType(ApiUtils.UTIL_INST_TYPE)
                .storageSpec(
                    new ClusterStorageSpec()
                        .volumeSize(50)
                        .storageType(ClusterStorageType.GP2)
                        .numVolumes(1)
                        .storageClass("standart")));
    return universeCreateSpec;
  }

  protected Universe createMulticloudUniverse(String name, String config) {
    Universe universe = createFromConfig(Provider.getOrBadRequest(providerUuid), name, config);
    DeviceInfo deviceInfo = ApiUtils.getDummyDeviceInfo(2, 54321);
    Universe.saveDetails(
        universe.getUniverseUUID(),
        univ -> {
          UserIntent userIntent = univ.getUniverseDetails().getPrimaryCluster().userIntent;
          ProviderSpecification providerSpecification = new ProviderSpecification();
          providerSpecification.setProviderUUID(providerUuid);
          providerSpecification.setProviderType(
              Provider.getOrBadRequest(providerUuid).getCloudCode());
          providerSpecification.setAccessKeyCode(ApiUtils.DEFAULT_ACCESS_KEY_CODE);
          providerSpecification.setImageBundleUUID(
              ImageBundle.getAll(providerUuid).get(0).getUuid());
          providerSpecification.setNodesSpecs(
              HierarchicalNodesSpec.RootNodesSpec.builder()
                  .tserverSpecification(
                      HierarchicalNodesSpec.NodeSpec.builder()
                          .instanceType(ApiUtils.UTIL_INST_TYPE)
                          .deviceInfo(deviceInfo)
                          .build())
                  .build());
          userIntent.providerSpecifications = new ArrayList<>(List.of(providerSpecification));
          //          userIntent.instanceType = ApiUtils.UTIL_INST_TYPE;
          //          userIntent.deviceInfo = deviceInfo;
        },
        false);
    return Universe.getOrBadRequest(universe.getUniverseUUID());
  }

  protected PerProviderResizeNodesSpec buildPerProviderResizeNodesSpec(
      UUID provider, String instanceType, int volumeSize) {
    ClusterResizeStorageSpec storageSpec = new ClusterResizeStorageSpec().volumeSize(volumeSize);
    ResizeProviderNodeSpec tserverSpec =
        new ResizeProviderNodeSpec().instanceType(instanceType).storageSpec(storageSpec);
    ResizeProviderRootNodesSpec nodesSpec =
        new ResizeProviderRootNodesSpec().tserverSpecification(tserverSpec);
    return new PerProviderResizeNodesSpec().provider(provider).nodesSpec(nodesSpec);
  }

  protected UniverseCreateSpec getUniverseCreateSpecWithRRV2() {
    UniverseCreateSpec universeCreateSpec = getUniverseCreateSpecV2();
    ClusterSpec primary = universeCreateSpec.getSpec().getClusters().get(0);
    ClusterSpec rrClusterSpec = new ClusterSpec();
    // Unset RR properties inherit from primary, except placement/partitions/nodeSpec.
    // TODO: Rename ASYNC to READ_REPLICA
    rrClusterSpec.setClusterType(ClusterTypeEnum.ASYNC);
    rrClusterSpec.setNumNodes(3);
    rrClusterSpec.setReplicationFactor(3);
    ClusterNodeSpec rrNodeSpec = primary.getNodeSpec();
    rrNodeSpec.setStorageSpec(rrNodeSpec.getStorageSpec().numVolumes(1));
    rrClusterSpec.setNodeSpec(rrNodeSpec);
    rrClusterSpec.setProviderSpec(primary.getProviderSpec());
    universeCreateSpec.getSpec().addClustersItem(rrClusterSpec);
    return universeCreateSpec;
  }

  // validations
  protected void validateUniverseCreateSpec(
      UniverseCreateSpec v2Univ, UniverseDefinitionTaskParams dbUniv) {
    assertThat(v2Univ.getArch().getValue(), is(dbUniv.arch.name()));
    validateUniverseSpec(v2Univ.getSpec(), dbUniv);
  }

  protected void validateUniverseSpec(UniverseSpec v2UnivSpec, Universe dbUniv) {
    UniverseDefinitionTaskParams dbUnivDetails = dbUniv.getUniverseDetails();
    assertThat(v2UnivSpec.getName(), is(dbUniv.getName()));
    validateUniverseSpec(v2UnivSpec, dbUnivDetails);
    validateUniverseSettings(v2UnivSpec.getUniverseSettings(), dbUniv);
  }

  private void validateUniverseSpec(
      UniverseSpec v2UnivSpec, UniverseDefinitionTaskParams dbUnivDetails) {
    UserIntent dbUserIntent = dbUnivDetails.getPrimaryCluster().userIntent;
    assertThat(v2UnivSpec.getYbSoftwareVersion(), is(dbUserIntent.ybSoftwareVersion));
    assertThat(dbUserIntent.useSystemd, is(true));
    if (v2UnivSpec.getUseTimeSync() == null) {
      assertThat(dbUserIntent.useTimeSync, is(false));
    } else {
      assertThat(v2UnivSpec.getUseTimeSync(), is(dbUserIntent.useTimeSync));
    }
    if (v2UnivSpec.getOverridePrebuiltAmiDbVersion() == null) {
      assertThat(dbUnivDetails.overridePrebuiltAmiDBVersion, is(false));
    } else {
      assertThat(
          v2UnivSpec.getOverridePrebuiltAmiDbVersion(),
          is(dbUnivDetails.overridePrebuiltAmiDBVersion));
    }
    if (StringUtils.isEmpty(v2UnivSpec.getRemotePackagePath())) {
      assertThat(dbUnivDetails.remotePackagePath, is(anyOf(emptyString(), nullValue())));
    } else {
      assertThat(v2UnivSpec.getRemotePackagePath(), is(dbUnivDetails.remotePackagePath));
    }
    validateUniverseNetworkginSpec(v2UnivSpec.getNetworkingSpec(), dbUnivDetails);
    validateEncryptionAtRest(
        v2UnivSpec.getEncryptionAtRestSpec(), dbUnivDetails.encryptionAtRestConfig);
    validateEncryptionInTransit(v2UnivSpec.getEncryptionInTransitSpec(), dbUnivDetails);
    validateYsqlSpec(v2UnivSpec.getYsql(), dbUnivDetails);
    validateYcqlSpec(v2UnivSpec.getYcql(), dbUnivDetails);
    validateClusters(v2UnivSpec.getClusters(), dbUnivDetails.clusters);
  }

  private void validateUniverseSettings(UniverseSettings v2UniverseSettings, Universe dbUniv) {
    if (v2UniverseSettings == null || v2UniverseSettings.getExpertMode() == null) {
      assertThat(getExpertMode(dbUniv), is(nullValue()));
    } else {
      assertThat(v2UniverseSettings.getExpertMode(), is(getExpertMode(dbUniv)));
    }
  }

  private void validateUniverseNetworkginSpec(
      UniverseNetworkingSpec v2NetworkingSpec, UniverseDefinitionTaskParams dbUniv) {
    validateUniverseNetworkingUserIntentFlags(v2NetworkingSpec, dbUniv);
    validateCommunicationPorts(
        v2NetworkingSpec.getCommunicationPorts(),
        dbUniv.communicationPorts,
        new CommunicationPorts());
  }

  private void validateUniverseNetworkingUserIntentFlags(
      UniverseNetworkingSpec v2NetworkingSpec, UniverseDefinitionTaskParams dbUniv) {
    UserIntent primaryUserIntent = dbUniv.getPrimaryCluster().userIntent;
    if (v2NetworkingSpec.getAssignPublicIp() == null) {
      assertThat(primaryUserIntent.assignPublicIP, is(true));
    } else {
      assertThat(v2NetworkingSpec.getAssignPublicIp(), is(primaryUserIntent.assignPublicIP));
    }
    if (v2NetworkingSpec.getAssignStaticPublicIp() == null) {
      assertThat(primaryUserIntent.assignStaticPublicIP, is(false));
    } else {
      assertThat(
          v2NetworkingSpec.getAssignStaticPublicIp(), is(primaryUserIntent.assignStaticPublicIP));
    }
    if (v2NetworkingSpec.getEnableIpv6() == null) {
      assertThat(primaryUserIntent.enableIPV6, is(false));
    } else {
      assertThat(v2NetworkingSpec.getEnableIpv6(), is(primaryUserIntent.enableIPV6));
    }
  }

  private void validateUniverseEditNetworkingSpec(
      UniverseNetworkingSpec v2EditNetworking,
      UniverseDefinitionTaskParams v1EditParams,
      UniverseNetworkingSpec currentNetworking) {
    if (v2EditNetworking.getCommunicationPorts() != null) {
      validateCommunicationPorts(
          v2EditNetworking.getCommunicationPorts(),
          v1EditParams.communicationPorts,
          Universe.getOrBadRequest(universeUuid).getUniverseDetails().communicationPorts);
    }
    UserIntent primaryUserIntent = v1EditParams.getPrimaryCluster().userIntent;
    assertEditFlagUnchangedWhenOmitted(
        v2EditNetworking.getAssignPublicIp(),
        primaryUserIntent.assignPublicIP,
        currentNetworking == null ? null : currentNetworking.getAssignPublicIp());
    assertEditFlagUnchangedWhenOmitted(
        v2EditNetworking.getAssignStaticPublicIp(),
        primaryUserIntent.assignStaticPublicIP,
        currentNetworking == null ? null : currentNetworking.getAssignStaticPublicIp());
    assertEditFlagUnchangedWhenOmitted(
        v2EditNetworking.getEnableIpv6(),
        primaryUserIntent.enableIPV6,
        currentNetworking == null ? null : currentNetworking.getEnableIpv6());
  }

  private void assertEditFlagUnchangedWhenOmitted(
      Boolean requested, boolean mapped, Boolean current) {
    if (requested == null) {
      if (current != null) {
        assertThat(mapped, is(current));
      }
    } else {
      assertThat(requested, is(mapped));
    }
  }

  private void validateCommunicationPorts(
      CommunicationPortsSpec v2CP, CommunicationPorts dbCP, CommunicationPorts defaultPorts) {
    if (v2CP.getMasterHttpPort() == null) {
      assertThat(dbCP.masterHttpPort, is(defaultPorts.masterHttpPort));
    } else {
      assertThat(dbCP.masterHttpPort, is(v2CP.getMasterHttpPort()));
    }
    if (v2CP.getMasterRpcPort() == null) {
      assertThat(dbCP.masterRpcPort, is(defaultPorts.masterRpcPort));
    } else {
      assertThat(dbCP.masterRpcPort, is(v2CP.getMasterRpcPort()));
    }
    if (v2CP.getNodeExporterPort() == null) {
      assertThat(dbCP.nodeExporterPort, is(defaultPorts.nodeExporterPort));
    } else {
      assertThat(dbCP.nodeExporterPort, is(v2CP.getNodeExporterPort()));
    }
    if (v2CP.getOtelCollectorMetricsPort() == null) {
      // default is coming from Provider runtime config yb.universe.otel_collector_metrics_port
      assertThat(dbCP.otelCollectorMetricsPort, is(defaultPorts.otelCollectorMetricsPort));
    } else {
      assertThat(dbCP.otelCollectorMetricsPort, is(v2CP.getOtelCollectorMetricsPort()));
    }
    if (v2CP.getRedisServerHttpPort() == null) {
      assertThat(dbCP.redisServerHttpPort, is(defaultPorts.redisServerHttpPort));
    } else {
      assertThat(dbCP.redisServerHttpPort, is(v2CP.getRedisServerHttpPort()));
    }
    if (v2CP.getRedisServerRpcPort() == null) {
      assertThat(dbCP.redisServerRpcPort, is(defaultPorts.redisServerRpcPort));
    } else {
      assertThat(dbCP.redisServerRpcPort, is(v2CP.getRedisServerRpcPort()));
    }
    if (v2CP.getTserverHttpPort() == null) {
      assertThat(dbCP.tserverHttpPort, is(defaultPorts.tserverHttpPort));
    } else {
      assertThat(dbCP.tserverHttpPort, is(v2CP.getTserverHttpPort()));
    }
    if (v2CP.getTserverRpcPort() == null) {
      assertThat(dbCP.tserverRpcPort, is(defaultPorts.tserverRpcPort));
    } else {
      assertThat(dbCP.tserverRpcPort, is(v2CP.getTserverRpcPort()));
    }
    if (v2CP.getYbControllerHttpPort() == null) {
      assertThat(dbCP.ybControllerHttpPort, is(defaultPorts.ybControllerHttpPort));
    } else {
      assertThat(dbCP.ybControllerHttpPort, is(v2CP.getYbControllerHttpPort()));
    }
    if (v2CP.getYbControllerRpcPort() == null) {
      assertThat(dbCP.ybControllerrRpcPort, is(defaultPorts.ybControllerrRpcPort));
    } else {
      assertThat(dbCP.ybControllerrRpcPort, is(v2CP.getYbControllerRpcPort()));
    }
    if (v2CP.getYqlServerHttpPort() == null) {
      assertThat(dbCP.yqlServerHttpPort, is(defaultPorts.yqlServerHttpPort));
    } else {
      assertThat(dbCP.yqlServerHttpPort, is(v2CP.getYqlServerHttpPort()));
    }
    if (v2CP.getYqlServerRpcPort() == null) {
      assertThat(dbCP.yqlServerRpcPort, is(defaultPorts.yqlServerRpcPort));
    } else {
      assertThat(dbCP.yqlServerRpcPort, is(v2CP.getYqlServerRpcPort()));
    }
    if (v2CP.getYsqlServerHttpPort() == null) {
      assertThat(dbCP.ysqlServerHttpPort, is(defaultPorts.ysqlServerHttpPort));
    } else {
      assertThat(dbCP.ysqlServerHttpPort, is(v2CP.getYsqlServerHttpPort()));
    }
    if (v2CP.getYsqlServerRpcPort() == null) {
      assertThat(dbCP.ysqlServerRpcPort, is(defaultPorts.ysqlServerRpcPort));
    } else {
      assertThat(dbCP.ysqlServerRpcPort, is(v2CP.getYsqlServerRpcPort()));
    }
    if (v2CP.getInternalYsqlServerRpcPort() == null) {
      assertThat(dbCP.internalYsqlServerRpcPort, is(defaultPorts.internalYsqlServerRpcPort));
    } else {
      assertThat(dbCP.internalYsqlServerRpcPort, is(v2CP.getInternalYsqlServerRpcPort()));
    }
  }

  private void validateEncryptionAtRest(EncryptionAtRestSpec v2Enc, EncryptionAtRestConfig dbEnc) {
    assertThat(v2Enc.getKmsConfigUuid(), is(dbEnc.kmsConfigUUID));
    assertThat(dbEnc.type, is(EncryptionAtRestUtil.KeyType.DATA_KEY));
  }

  private void validateEncryptionInTransit(
      EncryptionInTransitSpec v2EIT, UniverseDefinitionTaskParams dbUniv) {
    assertThat(
        v2EIT.getEnableNodeToNodeEncrypt(),
        is(dbUniv.getPrimaryCluster().userIntent.enableNodeToNodeEncrypt));
    assertThat(
        v2EIT.getEnableClientToNodeEncrypt(),
        is(dbUniv.getPrimaryCluster().userIntent.enableClientToNodeEncrypt));
    assertThat(v2EIT.getRootCa(), is(dbUniv.rootCA));
    assertThat(v2EIT.getClientRootCa(), is(dbUniv.getClientRootCA()));
    if (v2EIT.getRootCa() != null) {
      assertThat(
          dbUniv.rootAndClientRootCASame, is(v2EIT.getRootCa().equals(v2EIT.getClientRootCa())));
    } else {
      assertThat(dbUniv.rootAndClientRootCASame, is(true));
    }
  }

  private void validateYsqlSpec(YSQLSpec ysql, UniverseDefinitionTaskParams dbUniv) {
    if (ysql != null) {
      assertThat(ysql.getEnable(), is(dbUniv.getPrimaryCluster().userIntent.enableYSQL));
      assertThat(ysql.getEnableAuth(), is(dbUniv.getPrimaryCluster().userIntent.enableYSQLAuth));
      assertThat(
          ysql.getEnableConnectionPooling(),
          is(dbUniv.getPrimaryCluster().userIntent.enableConnectionPooling));
    } else {
      assertThat(dbUniv.getPrimaryCluster().userIntent.enableYSQL, is(false));
      assertThat(dbUniv.getPrimaryCluster().userIntent.enableYSQLAuth, is(false));
      assertThat(dbUniv.getPrimaryCluster().userIntent.enableConnectionPooling, is(false));
    }
  }

  private void validateYcqlSpec(YCQLSpec ycql, UniverseDefinitionTaskParams dbUniv) {
    if (ycql != null) {
      assertThat(ycql.getEnable(), is(dbUniv.getPrimaryCluster().userIntent.enableYCQL));
      assertThat(ycql.getEnableAuth(), is(dbUniv.getPrimaryCluster().userIntent.enableYCQLAuth));
    } else {
      assertThat(dbUniv.getPrimaryCluster().userIntent.enableYCQL, is(false));
      assertThat(dbUniv.getPrimaryCluster().userIntent.enableYCQLAuth, is(false));
    }
  }

  private void validateClusters(List<ClusterSpec> v2Clusters, List<Cluster> dbClusters) {
    assertThat(v2Clusters.size(), is(dbClusters.size()));
    ClusterSpec v2PrimaryCluster =
        v2Clusters.stream()
            .filter(c -> c.getClusterType().equals(ClusterTypeEnum.PRIMARY))
            .findAny()
            .orElse(null);
    for (int i = 0; i < v2Clusters.size(); i++) {
      validateCluster(v2Clusters.get(i), dbClusters.get(i), v2PrimaryCluster);
    }
  }

  private void validateCluster(
      ClusterSpec v2Cluster, Cluster dbCluster, ClusterSpec v2PrimaryCluster) {
    assertThat(v2Cluster.getClusterType().getValue(), is(dbCluster.clusterType.name()));
    assertThat(v2Cluster.getNumNodes(), is(dbCluster.userIntent.numNodes));
    assertThat(v2Cluster.getReplicationFactor(), is(dbCluster.userIntent.replicationFactor));
    validateClusterNodeSpec(
        v2Cluster.getNodeSpec(), dbCluster.userIntent, v2PrimaryCluster.getNodeSpec());
    if (v2Cluster.getPartitionsSpec() != null && v2Cluster.getPartitionsSpec().size() > 1) {
      assertThat(dbCluster.isGeoPartitioned(), is(true));
    }
    if (v2Cluster.getUseSpotInstance() == null) {
      if (v2PrimaryCluster.getUseSpotInstance() == null) {
        assertThat(dbCluster.userIntent.useSpotInstance, is(false));
      } else {
        assertThat(v2PrimaryCluster.getUseSpotInstance(), is(dbCluster.userIntent.useSpotInstance));
      }
    } else {
      assertThat(v2Cluster.getUseSpotInstance(), is(dbCluster.userIntent.useSpotInstance));
    }

    if (v2Cluster.getPartitionsSpec() == null || v2Cluster.getPartitionsSpec().isEmpty()) {
      validatePlacementSpec(v2Cluster.getPlacementSpec(), dbCluster.placementInfo);
    } else {
      validateGeoPartitions(v2Cluster, dbCluster);
    }
    if (!CollectionUtils.isEmpty(v2Cluster.getProviderSpecs())) {
      validateProviderSpecs(
          v2Cluster.getProviderSpecs(), dbCluster.userIntent.providerSpecifications);
    } else {
      validateClusterNodeSpec(
          v2Cluster.getNodeSpec(), dbCluster.userIntent, v2PrimaryCluster.getNodeSpec());
      validateProviderSpec(v2Cluster.getProviderSpec(), dbCluster);
      validateNetworkingSpec(
          v2Cluster.getNetworkingSpec(), dbCluster, v2PrimaryCluster.getNetworkingSpec());
    }

    validateGFlags(
        v2Cluster.getGflags(), dbCluster.userIntent.specificGFlags, v2PrimaryCluster.getGflags());
    if (v2Cluster.getInstanceTags() != null) {
      validateInstanceTags(
          v2Cluster.getInstanceTags(),
          dbCluster.userIntent.instanceTags,
          v2PrimaryCluster.getInstanceTags());
    }
    validateAuditLogConfig(
        v2Cluster.getAuditLogConfig(),
        dbCluster.userIntent.auditLogConfig,
        v2PrimaryCluster.getAuditLogConfig());
    validateQueryLogConfig(
        v2Cluster.getQueryLogConfig(),
        dbCluster.userIntent.queryLogConfig,
        v2PrimaryCluster.getQueryLogConfig());
  }

  private void validateProviderSpecs(
      List<ClusterPerProviderSpec> providerSpecs,
      List<UniverseDefinitionTaskParams.ProviderSpecification> providerSpecifications) {
    Map<UUID, UniverseDefinitionTaskParams.ProviderSpecification> byProvider =
        providerSpecifications.stream().collect(Collectors.toMap(p -> p.getProviderUUID(), p -> p));

    // Edit payloads may update a subset of providers; create payloads include the full set.
    assertThat(providerSpecs.size(), lessThanOrEqualTo(byProvider.size()));

    for (ClusterPerProviderSpec value : providerSpecs) {
      UniverseDefinitionTaskParams.ProviderSpecification providerSpecification =
          byProvider.get(value.getProvider());
      assertNotNull(providerSpecification);
      Provider provider = Provider.getOrBadRequest(value.getProvider());

      assertThat(providerSpecification.getProviderType(), is(provider.getCloudCode()));
      // Only assert fields present in the v2 payload (partial updates on edit leave others null).
      if (value.getAccessKeyCode() != null) {
        assertThat(providerSpecification.getAccessKeyCode(), is(value.getAccessKeyCode()));
      }
      if (value.getImageBundleUuid() != null) {
        assertThat(providerSpecification.getImageBundleUUID(), is(value.getImageBundleUuid()));
      }
      if (value.getAwsInstanceProfile() != null) {
        assertThat(
            providerSpecification.getAwsInstanceProfile(), is(value.getAwsInstanceProfile()));
      }
      if (value.getNodesSpecs() != null
          && value.getNodesSpecs().getTserverSpecification() != null) {
        if (value.getNodesSpecs().getTserverSpecification().getInstanceType() != null) {
          assertThat(
              providerSpecification.getNodesSpecs().getTserverSpecification().getInstanceType(),
              is(value.getNodesSpecs().getTserverSpecification().getInstanceType()));
        }
        if (value.getNodesSpecs().getTserverSpecification().getStorageSpec() != null) {
          validateStorageSpec(
              value.getNodesSpecs().getTserverSpecification().getStorageSpec(),
              providerSpecification.getNodesSpecs().getTserverSpecification().getDeviceInfo());
        }
      }
    }
  }

  private void validateGeoPartitions(ClusterSpec v2Cluster, Cluster dbCluster) {
    validateGeoPartitions(v2Cluster.getPartitionsSpec(), dbCluster);
  }

  private void validateGeoPartitions(List<ClusterPartitionSpec> geoPartitions, Cluster dbCluster) {
    assertThat(dbCluster.getPartitions().size(), is(geoPartitions.size()));

    int numNodes =
        dbCluster.getPartitions().stream()
            .flatMap(g -> g.getPlacement().azStream())
            .mapToInt(az -> az.numNodesInAZ)
            .sum();
    assertThat(numNodes, is(dbCluster.userIntent.numNodes));

    Map<UUID, Integer> countsByUUID = new HashMap<>();
    for (ClusterPartitionSpec partitionSpec : geoPartitions) {
      Optional<UniverseDefinitionTaskParams.PartitionInfo> geoPartitionInfo =
          dbCluster.getPartitions().stream()
              .filter(g -> partitionSpec.getName().equals(g.getName()))
              .findFirst();
      assertThat(geoPartitionInfo.isPresent(), is(true));
      assertThat(
          geoPartitionInfo.get().isDefaultPartition(), is(partitionSpec.getDefaultPartition()));

      validatePlacementSpec(partitionSpec.getPlacement(), geoPartitionInfo.get().getPlacement());

      Map<UUID, Integer> azMap =
          geoPartitionInfo
              .get()
              .getPlacement()
              .azStream()
              .collect(Collectors.toMap(az -> az.uuid, az -> az.numNodesInAZ));

      azMap.forEach(
          (uuid, count) -> {
            assertThat(countsByUUID.get(uuid), is(nullValue()));
            countsByUUID.put(uuid, count);
          });
    }
    assertThat(
        countsByUUID, is(PlacementInfoUtil.getAzUuidToNumNodes(dbCluster.getOverallPlacement())));
  }

  private void validateClusterNodeSpec(
      ClusterNodeSpec v2NodeSpec, UserIntent dbUserIntent, ClusterNodeSpec v2PrimaryNodeSpec) {
    if (v2NodeSpec == null) {
      assertTrue(dbUserIntent.isMulticloudSupport());
      return;
    }
    if (v2NodeSpec.getCgroupSize() == null) {
      assertThat(dbUserIntent.getCgroupSize(), is(nullValue()));
    } else {
      assertThat(v2NodeSpec.getCgroupSize(), is(dbUserIntent.getCgroupSize()));
    }
    if (v2NodeSpec.getInstanceType() == null) {
      assertThat(dbUserIntent.instanceType, is(nullValue()));
    } else {
      assertThat(v2NodeSpec.getInstanceType(), is(dbUserIntent.instanceType));
    }
    validateK8SNodeResourceSpec(v2NodeSpec, dbUserIntent);
    validateStorageSpec(
        v2NodeSpec.getStorageSpec(), dbUserIntent, v2PrimaryNodeSpec.getStorageSpec());
    validatePerProcessNodeSpecs(v2NodeSpec, dbUserIntent);
  }

  private void validatePerProcessNodeSpecs(ClusterNodeSpec v2NodeSpec, UserIntent dbUserIntent) {
    UserIntentOverrides overrides = dbUserIntent.getUserIntentOverrides();
    PerProcessDetails expectedTserverDetails = null;
    if (overrides != null && overrides.getPerProcess() != null) {
      expectedTserverDetails = overrides.getPerProcess().get(ServerType.TSERVER);
    }
    if (expectedTserverDetails != null) {
      assertThat(v2NodeSpec.getTserver(), is(notNullValue()));
      validatePerProcessNodeSpec(v2NodeSpec.getTserver(), expectedTserverDetails);
    } else {
      assertThat(v2NodeSpec.getTserver(), is(nullValue()));
    }

    PerProcessDetails expectedMasterDetails = null;
    if (overrides != null && overrides.getPerProcess() != null) {
      expectedMasterDetails = overrides.getPerProcess().get(ServerType.MASTER);
    }
    if (dbUserIntent.masterInstanceType != null || dbUserIntent.masterDeviceInfo != null) {
      if (expectedMasterDetails == null) {
        expectedMasterDetails = new PerProcessDetails();
      }
      if (dbUserIntent.masterInstanceType != null) {
        expectedMasterDetails.setInstanceType(dbUserIntent.masterInstanceType);
      }
      if (dbUserIntent.masterDeviceInfo != null) {
        expectedMasterDetails.setDeviceInfo(dbUserIntent.masterDeviceInfo);
      }
    }
    if (expectedMasterDetails != null) {
      assertThat(v2NodeSpec.getMaster(), is(notNullValue()));
      validatePerProcessNodeSpec(v2NodeSpec.getMaster(), expectedMasterDetails);
    } else {
      assertThat(v2NodeSpec.getMaster(), is(nullValue()));
    }
  }

  private void validatePerProcessNodeSpec(
      ClusterPerProcessNodeSpec v2NodeSpec, PerProcessDetails expectedDetails) {
    if (expectedDetails.getInstanceType() == null) {
      assertThat(v2NodeSpec.getInstanceType(), is(nullValue()));
    } else {
      assertThat(v2NodeSpec.getInstanceType(), is(expectedDetails.getInstanceType()));
    }
    if (expectedDetails.getDeviceInfo() == null) {
      assertThat(v2NodeSpec.getStorageSpec(), is(nullValue()));
    } else {
      validateStorageSpec(v2NodeSpec.getStorageSpec(), expectedDetails.getDeviceInfo());
    }
  }

  private void validateK8SNodeResourceSpec(ClusterNodeSpec v2NodeSpec, UserIntent dbUserIntent) {
    if (v2NodeSpec.getK8sMasterResourceSpec() == null) {
      assertThat(dbUserIntent.masterK8SNodeResourceSpec, is(nullValue()));
    }
    if (v2NodeSpec.getK8sTserverResourceSpec() == null) {
      assertThat(dbUserIntent.tserverK8SNodeResourceSpec, is(nullValue()));
      return;
    }
    K8SNodeResourceSpec v2MasterSpec = v2NodeSpec.getK8sMasterResourceSpec();
    assertThat(
        v2MasterSpec.getCpuCoreCount(), is(dbUserIntent.masterK8SNodeResourceSpec.cpuCoreCount));
    assertThat(v2MasterSpec.getMemoryGib(), is(dbUserIntent.masterK8SNodeResourceSpec.memoryGib));
    K8SNodeResourceSpec v2TserverSpec = v2NodeSpec.getK8sTserverResourceSpec();
    assertThat(
        v2TserverSpec.getCpuCoreCount(), is(dbUserIntent.tserverK8SNodeResourceSpec.cpuCoreCount));
    assertThat(v2TserverSpec.getMemoryGib(), is(dbUserIntent.tserverK8SNodeResourceSpec.memoryGib));
  }

  private void validateProviderSpec(ClusterProviderSpec v2ProviderSpec, Cluster dbCluster) {
    assertThat(v2ProviderSpec.getProvider(), is(UUID.fromString(dbCluster.userIntent.provider)));
    assertThat(v2ProviderSpec.getImageBundleUuid(), is(dbCluster.userIntent.imageBundleUUID));
    assertThat(v2ProviderSpec.getPreferredRegion(), is(dbCluster.userIntent.preferredRegion));
    assertThat(v2ProviderSpec.getAccessKeyCode(), is(dbCluster.userIntent.accessKeyCode));
    assertThat(
        v2ProviderSpec.getRegionList(),
        containsInAnyOrder(dbCluster.userIntent.regionList.toArray()));
    assertThat(v2ProviderSpec.getHelmOverrides(), is(dbCluster.userIntent.universeOverrides));
    assertThat(v2ProviderSpec.getAzHelmOverrides(), is(dbCluster.userIntent.azOverrides));
  }

  private void validatePlacementSpec(
      ClusterPlacementSpec v2PI, com.yugabyte.yw.models.helpers.PlacementInfo dbPI) {
    if (v2PI == null || v2PI.getCloudList() == null) {
      return;
    }
    assertThat(v2PI.getCloudList().size(), is(dbPI.cloudList.size()));
    for (PlacementCloud v2Cloud : v2PI.getCloudList()) {
      // find corresponding cloud in db cloud list
      com.yugabyte.yw.models.helpers.PlacementInfo.PlacementCloud dbCloud =
          dbPI.cloudList.stream()
              .filter(c -> c.uuid.equals(v2Cloud.getUuid()))
              .findFirst()
              .orElseThrow();
      assertThat(v2Cloud.getCode(), is(dbCloud.code));
      assertThat(v2Cloud.getDefaultRegion(), is(dbCloud.defaultRegion));
      verifyPlacementRegion(v2Cloud.getRegionList(), dbCloud.regionList);
    }
  }

  private void validateStorageSpec(
      ClusterStorageSpec v2StorageSpec,
      UserIntent dbUserIntent,
      ClusterStorageSpec v2PrimaryStorageSpec) {
    if (v2StorageSpec == null) {
      v2StorageSpec = v2PrimaryStorageSpec;
    }
    validateStorageSpec(
        v2StorageSpec,
        dbUserIntent.getBaseDeviceInfo(dbUserIntent.maybeGetSingleProviderUUID().get()));
  }

  private void validateStorageSpec(ClusterStorageSpec v2StorageSpec, DeviceInfo deviceInfo) {
    if (v2StorageSpec.getNumVolumes() == null) {
      assertThat(deviceInfo.numVolumes, is(nullValue()));
    } else {
      assertThat(v2StorageSpec.getNumVolumes(), is(deviceInfo.numVolumes));
    }
    if (v2StorageSpec.getVolumeSize() == null) {
      assertThat(deviceInfo.volumeSize, is(nullValue()));
    } else {
      assertThat(v2StorageSpec.getVolumeSize(), is(deviceInfo.volumeSize));
    }
    if (v2StorageSpec.getDiskIops() == null) {
      assertThat(deviceInfo.diskIops, is(nullValue()));
    } else {
      assertThat(v2StorageSpec.getDiskIops(), is(deviceInfo.diskIops));
    }
    if (v2StorageSpec.getMountPoints() == null) {
      assertThat(deviceInfo.mountPoints, is(nullValue()));
    } else {
      assertThat(v2StorageSpec.getMountPoints(), is(deviceInfo.mountPoints));
    }
    if (v2StorageSpec.getStorageClass() == null) {
      assertThat(deviceInfo.storageClass, anyOf(nullValue(), emptyString()));
    } else {
      assertThat(v2StorageSpec.getStorageClass(), is(deviceInfo.storageClass));
    }
    assertThat(v2StorageSpec.getStorageType().getValue(), is(deviceInfo.storageType.name()));
    assertThat(v2StorageSpec.getThroughput(), is(deviceInfo.throughput));
  }

  private void validateNetworkingSpec(
      ClusterNetworkingSpec v2NetworkingSpec,
      Cluster dbCluster,
      ClusterNetworkingSpec v2PrimaryNetworkingSpec) {
    if (v2NetworkingSpec == null) {
      v2NetworkingSpec = v2PrimaryNetworkingSpec;
    }
    assertThat(
        v2NetworkingSpec.getEnableExposingService().getValue(),
        is(dbCluster.userIntent.enableExposingService.name()));
    assertThat(v2NetworkingSpec.getEnableLb(), is(dbCluster.userIntent.enableLB));
    validateProxyConfig(v2NetworkingSpec.getProxyConfig(), dbCluster.userIntent.getProxyConfig());
    // TODO: validate tserver/master and az level properties when user intent overrides are used
  }

  private void validateProxyConfig(NodeProxyConfig v2ProxyConfig, ProxyConfig dbProxyConfig) {
    if (v2ProxyConfig == null) {
      assertThat(dbProxyConfig, is(nullValue()));
      return;
    }
    assertThat(v2ProxyConfig.getHttpProxy(), is(dbProxyConfig.getHttpProxy()));
    assertThat(v2ProxyConfig.getHttpsProxy(), is(dbProxyConfig.getHttpsProxy()));
    if (v2ProxyConfig.getNoProxyList() == null) {
      assertThat(dbProxyConfig.getNoProxyList(), is(nullValue()));
    } else {
      assertThat(
          v2ProxyConfig.getNoProxyList(), containsInAnyOrder(dbProxyConfig.getNoProxyList()));
    }
  }

  private void validateInstanceTags(
      Map<String, String> v2InstanceTags,
      Map<String, String> dbInstanceTags,
      Map<String, String> v2PrimaryInstanceTags) {
    if (v2InstanceTags == null) {
      v2InstanceTags = v2PrimaryInstanceTags;
    }
    if (v2InstanceTags == null) {
      assertThat(dbInstanceTags, is(nullValue()));
      return;
    }
    assertThat(v2InstanceTags.size(), is(dbInstanceTags.size()));
    v2InstanceTags
        .entrySet()
        .forEach(e -> assertThat(dbInstanceTags, hasEntry(e.getKey(), e.getValue())));
  }

  private void validateGFlags(
      ClusterGFlags v2GFlags, SpecificGFlags dbGFlags, ClusterGFlags v2PrimaryGFlags) {
    if (v2GFlags == null) {
      v2GFlags = v2PrimaryGFlags;
    }
    v2GFlags
        .getMaster()
        .entrySet()
        .forEach(
            e ->
                assertThat(
                    dbGFlags.getPerProcessFlags().value.get(ServerType.MASTER),
                    hasEntry(e.getKey(), e.getValue())));
    v2GFlags
        .getTserver()
        .entrySet()
        .forEach(
            e ->
                assertThat(
                    dbGFlags.getPerProcessFlags().value.get(ServerType.TSERVER),
                    hasEntry(e.getKey(), e.getValue())));
    v2GFlags
        .getAzGflags()
        .entrySet()
        .forEach(
            e -> {
              UUID azUuid = UUID.fromString(e.getKey());
              AvailabilityZoneGFlags azGFlags = e.getValue();
              azGFlags
                  .getMaster()
                  .entrySet()
                  .forEach(
                      m ->
                          assertThat(
                              dbGFlags.getPerAZ().get(azUuid).value.get(ServerType.MASTER),
                              hasEntry(m.getKey(), m.getValue())));
              azGFlags
                  .getTserver()
                  .entrySet()
                  .forEach(
                      t ->
                          assertThat(
                              dbGFlags.getPerAZ().get(azUuid).value.get(ServerType.TSERVER),
                              hasEntry(t.getKey(), t.getValue())));
            });
  }

  private void validateAuditLogConfig(
      AuditLogConfig v2AuditLogConfig,
      com.yugabyte.yw.models.helpers.exporters.audit.AuditLogConfig dbAuditLogConfig,
      AuditLogConfig v2PrimaryAuditLogConfig) {
    if (v2AuditLogConfig == null) {
      v2AuditLogConfig = v2PrimaryAuditLogConfig;
    }
    if (v2AuditLogConfig == null) {
      assertThat(dbAuditLogConfig, is(nullValue()));
      return;
    }
    // exportActive is normalized to false when no exporter is configured (see
    // AuditLogConfig.normalizeExportActive), so the expected DB value is the requested flag
    // (defaulting to true when unset) AND-ed with "has at least one exporter".
    boolean expectedAuditExportActive =
        (v2AuditLogConfig.getExportActive() == null || v2AuditLogConfig.getExportActive())
            && v2AuditLogConfig.getUniverseLogsExporterConfig() != null
            && !v2AuditLogConfig.getUniverseLogsExporterConfig().isEmpty();
    assertThat(dbAuditLogConfig.isExportActive(), is(expectedAuditExportActive));
    assertThat(
        v2AuditLogConfig.getUniverseLogsExporterConfig().size(),
        is(dbAuditLogConfig.getUniverseLogsExporterConfig().size()));
    for (int i = 0; i < v2AuditLogConfig.getUniverseLogsExporterConfig().size(); i++) {
      validateUniverseLogsExportedConfig(
          v2AuditLogConfig.getUniverseLogsExporterConfig().get(i),
          dbAuditLogConfig.getUniverseLogsExporterConfig().get(i));
    }
    validateYsqlAuditConfig(
        v2AuditLogConfig.getYsqlAuditConfig(), dbAuditLogConfig.getYsqlAuditConfig());
    validateYcqlAuditConfig(
        v2AuditLogConfig.getYcqlAuditConfig(), dbAuditLogConfig.getYcqlAuditConfig());
  }

  private void validateQueryLogConfig(
      QueryLogConfig v2QueryLogConfig,
      com.yugabyte.yw.models.helpers.exporters.query.QueryLogConfig dbQueryLogConfig,
      QueryLogConfig v2PrimaryQueryLogConfig) {
    if (v2QueryLogConfig == null) {
      v2QueryLogConfig = v2PrimaryQueryLogConfig;
    }
    if (v2QueryLogConfig == null) {
      assertThat(dbQueryLogConfig, is(nullValue()));
      return;
    }
    // exportActive is normalized to false when no exporter is configured (see
    // QueryLogConfig.normalizeExportActive), so the expected DB value is the requested flag
    // (defaulting to true when unset) AND-ed with "has at least one exporter".
    boolean expectedQueryExportActive =
        (v2QueryLogConfig.getExportActive() == null || v2QueryLogConfig.getExportActive())
            && v2QueryLogConfig.getUniverseLogsExporterConfig() != null
            && !v2QueryLogConfig.getUniverseLogsExporterConfig().isEmpty();
    assertThat(dbQueryLogConfig.isExportActive(), is(expectedQueryExportActive));
    assertThat(
        v2QueryLogConfig.getUniverseLogsExporterConfig().size(),
        is(dbQueryLogConfig.getUniverseLogsExporterConfig().size()));
    for (int i = 0; i < v2QueryLogConfig.getUniverseLogsExporterConfig().size(); i++) {
      validateUniverseLogsExportedConfig(
          v2QueryLogConfig.getUniverseLogsExporterConfig().get(i),
          dbQueryLogConfig.getUniverseLogsExporterConfig().get(i));
    }
    validateYsqlQueryLogConfig(
        v2QueryLogConfig.getYsqlQueryLogConfig(), dbQueryLogConfig.getYsqlQueryLogConfig());
  }

  private void validateUniverseLogsExportedConfig(
      UniverseLogsExporterConfig v2UniverseLogsExporterConfig,
      com.yugabyte.yw.models.helpers.exporters.audit.UniverseLogsExporterConfig
          dbUniverseLogsExporterConfig) {
    if (v2UniverseLogsExporterConfig == null) {
      assertThat(dbUniverseLogsExporterConfig, is(nullValue()));
      return;
    }
    assertThat(
        v2UniverseLogsExporterConfig.getExporterUuid(),
        is(dbUniverseLogsExporterConfig.getExporterUuid()));
    v2UniverseLogsExporterConfig
        .getAdditionalTags()
        .entrySet()
        .forEach(
            e ->
                assertThat(
                    dbUniverseLogsExporterConfig.getAdditionalTags(),
                    hasEntry(e.getKey(), e.getValue())));
  }

  private void validateUniverseLogsExportedConfig(
      UniverseQueryLogsExporterConfig v2UniverseLogsExporterConfig,
      com.yugabyte.yw.models.helpers.exporters.query.UniverseQueryLogsExporterConfig
          dbUniverseLogsExporterConfig) {
    if (v2UniverseLogsExporterConfig == null) {
      assertThat(dbUniverseLogsExporterConfig, is(nullValue()));
      return;
    }
    assertThat(
        v2UniverseLogsExporterConfig.getExporterUuid(),
        is(dbUniverseLogsExporterConfig.getExporterUuid()));
    v2UniverseLogsExporterConfig
        .getAdditionalTags()
        .entrySet()
        .forEach(
            e ->
                assertThat(
                    dbUniverseLogsExporterConfig.getAdditionalTags(),
                    hasEntry(e.getKey(), e.getValue())));
  }

  private void validateYsqlAuditConfig(
      YSQLAuditConfig v2YsqlAuditConfig,
      com.yugabyte.yw.models.helpers.exporters.audit.YSQLAuditConfig dbYsqlAuditConfig) {
    if (v2YsqlAuditConfig == null) {
      assertThat(dbYsqlAuditConfig, is(nullValue()));
      return;
    }
    Set<String> v2ClassNames =
        v2YsqlAuditConfig.getClasses().stream().map(c -> c.getValue()).collect(Collectors.toSet());
    Set<String> dbClasseNames =
        dbYsqlAuditConfig.getClasses().stream().map(c -> c.name()).collect(Collectors.toSet());
    assertThat(v2ClassNames, containsInAnyOrder(dbClasseNames.toArray()));
    assertThat(v2YsqlAuditConfig.getEnabled(), is(dbYsqlAuditConfig.isEnabled()));
    assertThat(v2YsqlAuditConfig.getLogCatalog(), is(dbYsqlAuditConfig.isLogCatalog()));
    assertThat(v2YsqlAuditConfig.getLogClient(), is(dbYsqlAuditConfig.isLogClient()));
    if (v2YsqlAuditConfig.getLogLevel() == null) {
      assertThat(dbYsqlAuditConfig.getLogLevel(), is(nullValue()));
    } else {
      assertThat(
          v2YsqlAuditConfig.getLogLevel().getValue(), is(dbYsqlAuditConfig.getLogLevel().name()));
    }
    assertThat(v2YsqlAuditConfig.getLogParameter(), is(dbYsqlAuditConfig.isLogParameter()));
    assertThat(
        v2YsqlAuditConfig.getLogParameterMaxSize(), is(dbYsqlAuditConfig.getLogParameterMaxSize()));
    assertThat(v2YsqlAuditConfig.getLogRelation(), is(dbYsqlAuditConfig.isLogRelation()));
    assertThat(v2YsqlAuditConfig.getLogRows(), is(dbYsqlAuditConfig.isLogRows()));
    assertThat(v2YsqlAuditConfig.getLogStatement(), is(dbYsqlAuditConfig.isLogStatement()));
    assertThat(v2YsqlAuditConfig.getLogStatementOnce(), is(dbYsqlAuditConfig.isLogStatementOnce()));
  }

  private void validateYsqlQueryLogConfig(
      YSQLQueryLogConfig v2YsqlQueryLogConfig,
      com.yugabyte.yw.models.helpers.exporters.query.YSQLQueryLogConfig dbYsqlQueryLogConfig) {
    if (v2YsqlQueryLogConfig == null) {
      assertThat(dbYsqlQueryLogConfig, is(nullValue()));
      return;
    }
    assertThat(v2YsqlQueryLogConfig.getEnabled(), is(dbYsqlQueryLogConfig.isEnabled()));
    if (v2YsqlQueryLogConfig.getLogStatement() == null) {
      assertThat(dbYsqlQueryLogConfig.getLogStatement().name(), is("NONE"));
    } else {
      assertThat(
          v2YsqlQueryLogConfig.getLogStatement().getValue(),
          is(dbYsqlQueryLogConfig.getLogStatement().name()));
    }
    if (v2YsqlQueryLogConfig.getLogMinErrorStatement() == null) {
      assertThat(dbYsqlQueryLogConfig.getLogMinErrorStatement().name(), is("ERROR"));
    } else {
      assertThat(
          v2YsqlQueryLogConfig.getLogMinErrorStatement().getValue(),
          is(dbYsqlQueryLogConfig.getLogMinErrorStatement().name()));
    }
    if (v2YsqlQueryLogConfig.getLogErrorVerbosity() == null) {
      assertThat(dbYsqlQueryLogConfig.getLogErrorVerbosity().name(), is("DEFAULT"));
    } else {
      assertThat(
          v2YsqlQueryLogConfig.getLogErrorVerbosity().getValue(),
          is(dbYsqlQueryLogConfig.getLogErrorVerbosity().name()));
    }
    assertThat(v2YsqlQueryLogConfig.getLogDuration(), is(dbYsqlQueryLogConfig.isLogDuration()));
    assertThat(
        v2YsqlQueryLogConfig.getDebugPrintPlan(), is(dbYsqlQueryLogConfig.isDebugPrintPlan()));
    assertThat(
        v2YsqlQueryLogConfig.getLogConnections(), is(dbYsqlQueryLogConfig.isLogConnections()));
    assertThat(
        v2YsqlQueryLogConfig.getLogDisconnections(),
        is(dbYsqlQueryLogConfig.isLogDisconnections()));
    if (v2YsqlQueryLogConfig.getLogMinDurationStatement() == null) {
      assertThat(dbYsqlQueryLogConfig.getLogMinDurationStatement(), is(-1));
    } else {
      assertThat(
          v2YsqlQueryLogConfig.getLogMinDurationStatement(),
          is(dbYsqlQueryLogConfig.getLogMinDurationStatement()));
    }
  }

  private void validateYcqlAuditConfig(
      YCQLAuditConfig v2YcqlAuditConfig,
      com.yugabyte.yw.models.helpers.exporters.audit.YCQLAuditConfig dbYcqlAuditConfig) {
    if (v2YcqlAuditConfig == null) {
      assertThat(dbYcqlAuditConfig, is(nullValue()));
      return;
    }
    assertThat(v2YcqlAuditConfig.getEnabled(), is(dbYcqlAuditConfig.isEnabled()));
    Set<String> v2ExcludedCategories =
        v2YcqlAuditConfig.getExcludedCategories() != null
            ? v2YcqlAuditConfig.getExcludedCategories().stream()
                .map(e -> e.getValue())
                .collect(Collectors.toSet())
            : Set.of();
    Set<String> dbExcludedCategories =
        dbYcqlAuditConfig.getExcludedCategories() != null
            ? dbYcqlAuditConfig.getExcludedCategories().stream()
                .map(e -> e.name())
                .collect(Collectors.toSet())
            : Set.of();
    assertThat(v2ExcludedCategories, containsInAnyOrder(dbExcludedCategories.toArray()));
    if (v2YcqlAuditConfig.getExcludedKeyspaces() == null) {
      assertThat(dbYcqlAuditConfig.getExcludedKeyspaces(), is(nullValue()));
    } else {
      assertThat(
          v2YcqlAuditConfig.getExcludedKeyspaces(),
          containsInAnyOrder(dbYcqlAuditConfig.getExcludedKeyspaces().toArray()));
    }
    if (v2YcqlAuditConfig.getExcludedUsers() == null) {
      assertThat(dbYcqlAuditConfig.getExcludedUsers(), is(nullValue()));
    } else {
      assertThat(
          v2YcqlAuditConfig.getExcludedUsers(),
          containsInAnyOrder(dbYcqlAuditConfig.getExcludedUsers().toArray()));
    }
    Set<String> v2IncludedCategories =
        v2YcqlAuditConfig.getIncludedCategories() != null
            ? v2YcqlAuditConfig.getIncludedCategories().stream()
                .map(e -> e.getValue())
                .collect(Collectors.toSet())
            : Set.of();
    Set<String> dbIncludedCategories =
        dbYcqlAuditConfig.getIncludedCategories() != null
            ? dbYcqlAuditConfig.getIncludedCategories().stream()
                .map(e -> e.name())
                .collect(Collectors.toSet())
            : Set.of();
    assertThat(v2IncludedCategories, containsInAnyOrder(dbIncludedCategories.toArray()));
    if (v2YcqlAuditConfig.getIncludedKeyspaces() == null) {
      assertThat(dbYcqlAuditConfig.getIncludedKeyspaces(), is(nullValue()));
    } else {
      assertThat(
          v2YcqlAuditConfig.getIncludedKeyspaces(),
          containsInAnyOrder(dbYcqlAuditConfig.getIncludedKeyspaces().toArray()));
    }
    if (v2YcqlAuditConfig.getIncludedUsers() == null) {
      assertThat(dbYcqlAuditConfig.getIncludedUsers(), is(nullValue()));
    } else {
      assertThat(
          v2YcqlAuditConfig.getIncludedUsers(),
          containsInAnyOrder(dbYcqlAuditConfig.getIncludedUsers().toArray()));
    }
    if (v2YcqlAuditConfig.getLogLevel() == null) {
      assertThat(dbYcqlAuditConfig.getLogLevel(), is(nullValue()));
    } else {
      assertThat(
          v2YcqlAuditConfig.getLogLevel().getValue(), is(dbYcqlAuditConfig.getLogLevel().name()));
    }
  }

  protected void validateUniverseInfo(UniverseInfo v2UnivInfo, Universe dbUniverse) {
    UniverseDefinitionTaskParams dbUniv = dbUniverse.getUniverseDetails();
    validateAllowedTasksOnFailure(v2UnivInfo.getAllowedTasksOnFailure(), dbUniv);
    if (v2UnivInfo.getArch() == null) {
      // default image bundle arch used in cloud provider in this test is aarch64
      assertThat(dbUniv.arch, is(PublicCloudConstants.Architecture.aarch64));
    } else {
      assertThat(v2UnivInfo.getArch().getValue(), is(dbUniv.arch.name()));
    }
    validateClustersInfo(v2UnivInfo.getClusters(), dbUniverse);
    OffsetDateTime dbCreationDate =
        dbUniverse
            .getCreationDate()
            .toInstant()
            .truncatedTo(ChronoUnit.MILLIS)
            .atOffset(ZoneOffset.UTC);
    validateUser(v2UnivInfo.getCreatingUser(), dbUniv.creatingUser);
    assertThat(v2UnivInfo.getCreationDate().compareTo(dbCreationDate), is(0));
    com.yugabyte.yw.forms.UniverseResp v1UniverseResp =
        new com.yugabyte.yw.forms.UniverseResp(dbUniverse);
    assertThat(
        v2UnivInfo.getDnsName(),
        is(v1UniverseResp.getDnsName(customer, Provider.getOrBadRequest(providerUuid))));
    assertThat(v2UnivInfo.getDrConfigUuidsAsSource(), is(v1UniverseResp.drConfigUuidsAsSource));
    assertThat(v2UnivInfo.getDrConfigUuidsAsTarget(), is(v1UniverseResp.drConfigUuidsAsTarget));
    validateEncryptionAtRestInfo(
        v2UnivInfo.getEncryptionAtRestInfo(), dbUniv.encryptionAtRestConfig);
    assertThat(
        v2UnivInfo.getIsKubernetesOperatorControlled(), is(dbUniv.isKubernetesOperatorControlled));
    assertThat(v2UnivInfo.getIsSoftwareRollbackAllowed(), is(dbUniv.isSoftwareRollbackAllowed));
    validateNodeDetailsSet(v2UnivInfo.getNodeDetailsSet(), dbUniv.nodeDetailsSet);
    assertThat(v2UnivInfo.getNodePrefix(), is(dbUniv.nodePrefix));
    assertThat(v2UnivInfo.getNodesResizeAvailable(), is(dbUniv.nodesResizeAvailable));
    assertThat(v2UnivInfo.getOtelCollectorEnabled(), is(dbUniv.otelCollectorEnabled));
    assertThat(
        v2UnivInfo.getPlacementModificationTaskUuid(), is(dbUniv.placementModificationTaskUuid));
    assertThat(v2UnivInfo.getPreviousTaskUuid(), is(dbUniv.getPreviousTaskUUID()));
    validatePreviousSoftwareDetails(
        v2UnivInfo.getPreviousYbSoftwareDetails(), dbUniv.prevYBSoftwareConfig);
    Context context = new Context(mockRuntimeConfig, dbUniverse);
    com.yugabyte.yw.cloud.UniverseResourceDetails v1UniverseResourceDetails =
        com.yugabyte.yw.cloud.UniverseResourceDetails.create(
            Optional.empty(),
            dbUniverse.getNodes(),
            dbUniverse.getUniverseDetails(),
            context,
            true);
    validateUniverseInfoResources(v2UnivInfo.getResources(), v1UniverseResourceDetails);
    assertThat(
        v2UnivInfo.getSoftwareUpgradeState().getValue(), is(dbUniv.softwareUpgradeState.name()));
    assertThat(v2UnivInfo.getUniversePaused(), is(dbUniv.universePaused));
    assertThat(v2UnivInfo.getUniverseUuid(), is(dbUniverse.getUniverseUUID()));
    assertThat(v2UnivInfo.getUpdateInProgress(), is(dbUniv.updateInProgress));
    assertThat(v2UnivInfo.getUpdateSucceeded(), is(dbUniv.updateSucceeded));
    if (v2UnivInfo.getUpdatingTask() == null) {
      assertThat(dbUniv.updatingTask, is(nullValue()));
    } else {
      assertThat(v2UnivInfo.getUpdatingTask(), is(dbUniv.updatingTask.name()));
    }
    assertThat(v2UnivInfo.getUpdatingTaskUuid(), is(dbUniv.updatingTaskUUID));
    assertThat(v2UnivInfo.getVersion(), is(dbUniverse.getVersion()));
    assertThat(v2UnivInfo.getYbaUrl(), is(dbUniv.platformUrl));
    assertThat(v2UnivInfo.getYbcSoftwareVersion(), is(dbUniv.getYbcSoftwareVersion()));
    validateXClusterInfo(v2UnivInfo.getxClusterInfo(), dbUniv.xClusterInfo);
  }

  private void validateAllowedTasksOnFailure(
      AllowedTasksOnFailure allowedTasksOnFailure, UniverseDefinitionTaskParams dbUniv) {
    if (dbUniv.placementModificationTaskUuid == null) {
      assertThat(allowedTasksOnFailure, is(nullValue()));
      return;
    }
    assertThat(allowedTasksOnFailure, isNotNull());
    AllowedTasks allowedTasks =
        UniverseTaskBase.getAllowedTasksOnFailure(dbUniv.placementModificationTaskUuid);
    assertThat(allowedTasksOnFailure.getRestricted(), is(allowedTasks.isRestricted()));
    assertThat(
        allowedTasksOnFailure.getTaskTypes(),
        is(new AllowedUniverseTasksResp(allowedTasks).getTaskIds()));
  }

  private void validateClustersInfo(List<ClusterInfo> v2Clusters, Universe dbUniverse) {
    UniverseDefinitionTaskParams dbUniv = dbUniverse.getUniverseDetails();
    assertThat(v2Clusters.size(), is(dbUniv.clusters.size()));
    v2Clusters.forEach(
        v2Cluster -> {
          Cluster dbCluster =
              dbUniv.clusters.stream()
                  .filter(dbCls -> dbCls.uuid.equals(v2Cluster.getUuid()))
                  .findFirst()
                  .orElseThrow();
          validateClusterInfo(v2Cluster, dbCluster);
        });
  }

  private void validateClusterInfo(ClusterInfo v2Cluster, Cluster dbCluster) {
    assertThat(v2Cluster.getUuid(), is(dbCluster.uuid));
    assertThat(v2Cluster.getSpotPrice(), is(dbCluster.userIntent.spotPrice));
  }

  private void validateEncryptionAtRestInfo(
      EncryptionAtRestInfo v2EncryptionAtRestInfo,
      EncryptionAtRestConfig dbEncryptionAtRestConfig) {
    if (v2EncryptionAtRestInfo.getEncryptionAtRestStatus() == null) {
      assertThat(dbEncryptionAtRestConfig.encryptionAtRestEnabled, is(false));
    } else {
      assertThat(
          v2EncryptionAtRestInfo.getEncryptionAtRestStatus(),
          is(dbEncryptionAtRestConfig.encryptionAtRestEnabled));
    }
  }

  private void verifyPlacementRegion(
      List<PlacementRegion> v2RegionList,
      List<com.yugabyte.yw.models.helpers.PlacementInfo.PlacementRegion> dbRegionList) {
    if (v2RegionList == null) {
      assertThat(dbRegionList, is(nullValue()));
      return;
    }
    for (PlacementRegion v2Region : v2RegionList) {
      // find corresponding region in db region list
      com.yugabyte.yw.models.helpers.PlacementInfo.PlacementRegion dbRegion =
          dbRegionList.stream()
              .filter(r -> r.uuid.equals(v2Region.getUuid()))
              .findFirst()
              .orElseThrow();
      assertThat(v2Region.getCode(), is(dbRegion.code));
      assertThat(v2Region.getName(), is(dbRegion.name));
      assertThat(v2Region.getLbFqdn(), is(dbRegion.lbFQDN));
      verifyPlacementZone(v2Region.getAzList(), dbRegion.azList);
    }
  }

  private void verifyPlacementZone(
      List<PlacementAZ> v2AzList,
      List<com.yugabyte.yw.models.helpers.PlacementInfo.PlacementAZ> dbAzList) {
    if (v2AzList == null) {
      assertThat(dbAzList, is(nullValue()));
      return;
    }
    for (PlacementAZ v2Az : v2AzList) {
      // find corresponding az in db az list
      com.yugabyte.yw.models.helpers.PlacementInfo.PlacementAZ dbAz =
          dbAzList.stream().filter(a -> a.uuid.equals(v2Az.getUuid())).findFirst().orElseThrow();
      assertThat(v2Az.getLeaderAffinity(), is(dbAz.isAffinitized));
      assertThat(v2Az.getLbName(), is(dbAz.lbName));
      assertThat(v2Az.getName(), is(dbAz.name));
      assertThat(v2Az.getNumNodesInAz(), is(dbAz.numNodesInAZ));
      int v2RF = Optional.ofNullable(v2Az.getReplicationFactor()).orElse(0);
      assertThat(v2Az.getName() + " has replication factor", v2RF, is(dbAz.replicationFactor));
      assertThat(v2Az.getSecondarySubnet(), is(dbAz.secondarySubnet));
      assertThat(v2Az.getSubnet(), is(dbAz.subnet));
      assertThat(
          Optional.ofNullable(v2Az.getLeaderPreference()).orElse(0), is(dbAz.leaderPreference));
    }
  }

  private void validateNodeDetailsSet(
      List<NodeDetails> v2NodeDetailsSet,
      Set<com.yugabyte.yw.models.helpers.NodeDetails> dbNodeDetailsSet) {
    if (v2NodeDetailsSet == null || v2NodeDetailsSet.size() == 0) {
      assertThat(
          dbNodeDetailsSet,
          anyOf(nullValue(), emptyCollectionOf(com.yugabyte.yw.models.helpers.NodeDetails.class)));
      return;
    }
    for (NodeDetails v2NodeDetail : v2NodeDetailsSet) {
      // find the corresponding NodeDetail in dbNodeDetailSet
      com.yugabyte.yw.models.helpers.NodeDetails dbNodeDetail =
          dbNodeDetailsSet.stream()
              .filter(
                  n ->
                      v2NodeDetail.getNodeIdx().equals(n.nodeIdx)
                          && v2NodeDetail.getPlacementUuid().equals(n.placementUuid))
              .findAny()
              .orElseThrow();
      validateNodeDetail(v2NodeDetail, dbNodeDetail);
    }
  }

  private void validatePreviousSoftwareDetails(
      YbSoftwareDetails v2PrevSoftware, PrevYBSoftwareConfig dbPrevSoftware) {
    if (v2PrevSoftware == null) {
      assertThat(dbPrevSoftware, is(nullValue()));
      return;
    }
    assertThat(v2PrevSoftware.getYbSoftwareVersion(), is(dbPrevSoftware.getSoftwareVersion()));
    assertThat(
        v2PrevSoftware.getAutoFlagConfigVersion(), is(dbPrevSoftware.getAutoFlagConfigVersion()));
  }

  private void validateUniverseInfoResources(
      UniverseResourceDetails v2Resources,
      com.yugabyte.yw.cloud.UniverseResourceDetails v1Resources) {
    if (v2Resources == null) {
      assertThat(v1Resources, is(nullValue()));
      return;
    }
    if (v2Resources.getAzList() == null) {
      assertThat(v1Resources.azList, is(nullValue()));
    } else {
      assertThat(v2Resources.getAzList(), containsInAnyOrder(v1Resources.azList.toArray()));
    }
    assertThat(v2Resources.getEbsPricePerHour(), is(v1Resources.ebsPricePerHour));
    assertThat(v2Resources.getGp3FreePiops(), is(v1Resources.gp3FreePiops));
    assertThat(v2Resources.getGp3FreeThroughput(), is(v1Resources.gp3FreeThroughput));
    assertThat(v2Resources.getMemSizeGb(), is(v1Resources.memSizeGB));
    assertThat(v2Resources.getNumCores(), is(v1Resources.numCores));
    assertThat(v2Resources.getNumNodes(), is(v1Resources.numNodes));
    assertThat(v2Resources.getPricePerHour(), is(v1Resources.pricePerHour));
    assertThat(v2Resources.getPricingKnown(), is(v1Resources.pricingKnown));
    assertThat(v2Resources.getVolumeCount(), is(v1Resources.volumeCount));
    assertThat(v2Resources.getVolumeSizeGb(), is(v1Resources.volumeSizeGB));
  }

  private void validateNodeDetail(
      NodeDetails v2NodeDetail, com.yugabyte.yw.models.helpers.NodeDetails dbNodeDetail) {
    if (v2NodeDetail == null) {
      assertThat(dbNodeDetail, is(nullValue()));
      return;
    }
    assertThat(v2NodeDetail.getAzUuid(), is(dbNodeDetail.azUuid));
    validateCloudSpecificInfo(v2NodeDetail.getCloudInfo(), dbNodeDetail.cloudInfo);
    assertThat(v2NodeDetail.getCronsActive(), is(dbNodeDetail.cronsActive));
    if (v2NodeDetail.getDedicatedTo() == null) {
      assertThat(dbNodeDetail.dedicatedTo, is(nullValue()));
    } else {
      assertThat(v2NodeDetail.getDedicatedTo().getValue(), is(dbNodeDetail.dedicatedTo.name()));
    }
    assertThat(v2NodeDetail.getDisksAreMountedByUuid(), is(dbNodeDetail.disksAreMountedByUUID));
    assertThat(v2NodeDetail.getIsMaster(), is(dbNodeDetail.isMaster));
    assertThat(v2NodeDetail.getIsRedisServer(), is(dbNodeDetail.isRedisServer));
    assertThat(v2NodeDetail.getIsTserver(), is(dbNodeDetail.isTserver));
    assertThat(v2NodeDetail.getIsYqlServer(), is(dbNodeDetail.isYqlServer));
    assertThat(v2NodeDetail.getIsYsqlServer(), is(dbNodeDetail.isYsqlServer));
    if (v2NodeDetail.getLastVolumeUpdateTime() == null) {
      assertThat(dbNodeDetail.lastVolumeUpdateTime, is(nullValue()));
    } else {
      // might need to use compareTo() method instead?
      assertThat(v2NodeDetail.getLastVolumeUpdateTime(), is(dbNodeDetail.lastVolumeUpdateTime));
    }
    assertThat(v2NodeDetail.getMachineImage(), is(dbNodeDetail.machineImage));
    if (v2NodeDetail.getMasterState() == null) {
      assertThat(dbNodeDetail.masterState, is(nullValue()));
    } else {
      assertThat(v2NodeDetail.getMasterState().getValue(), is(dbNodeDetail.masterState.name()));
    }
    assertThat(v2NodeDetail.getNodeIdx(), is(dbNodeDetail.nodeIdx));
    assertThat(v2NodeDetail.getNodeName(), is(dbNodeDetail.nodeName));
    assertThat(v2NodeDetail.getPlacementUuid(), is(dbNodeDetail.placementUuid));
    assertThat(v2NodeDetail.getSshPortOverride(), is(dbNodeDetail.sshPortOverride));
    assertThat(v2NodeDetail.getSshUserOverride(), is(dbNodeDetail.sshUserOverride));
    if (v2NodeDetail.getState() == null) {
      assertThat(dbNodeDetail.state, is(nullValue()));
    } else {
      assertThat(v2NodeDetail.getState().getValue(), is(dbNodeDetail.state.name()));
    }
    assertThat(v2NodeDetail.getYbPrebuiltAmi(), is(dbNodeDetail.ybPrebuiltAmi));
  }

  private void validateCloudSpecificInfo(
      CloudSpecificInfo v2CloudInfo, com.yugabyte.yw.models.helpers.CloudSpecificInfo dbCloudInfo) {
    if (v2CloudInfo == null) {
      assertThat(dbCloudInfo, is(nullValue()));
      return;
    }
    if (v2CloudInfo.getAssignPublicIp() == null) {
      assertThat(dbCloudInfo.assignPublicIP, is(true));
    } else {
      assertThat(v2CloudInfo.getAssignPublicIp(), is(dbCloudInfo.assignPublicIP));
    }
    assertThat(v2CloudInfo.getAz(), is(dbCloudInfo.az));
    assertThat(v2CloudInfo.getCloud(), is(dbCloudInfo.cloud));
    assertThat(v2CloudInfo.getId(), is(dbCloudInfo.id));
    assertThat(v2CloudInfo.getInstanceType(), is(dbCloudInfo.instance_type));
    assertThat(v2CloudInfo.getKubernetesNamespace(), is(dbCloudInfo.kubernetesNamespace));
    assertThat(v2CloudInfo.getKubernetesPodName(), is(dbCloudInfo.kubernetesPodName));
    if (v2CloudInfo.getLunIndexes() != null) {
      assertThat(v2CloudInfo.getLunIndexes(), containsInAnyOrder(dbCloudInfo.lun_indexes));
    }
    assertThat(v2CloudInfo.getMountRoots(), is(dbCloudInfo.mount_roots));
    assertThat(v2CloudInfo.getPrivateDns(), is(dbCloudInfo.private_dns));
    assertThat(v2CloudInfo.getPrivateIp(), is(dbCloudInfo.private_ip));
    assertThat(v2CloudInfo.getPublicDns(), is(dbCloudInfo.public_dns));
    assertThat(v2CloudInfo.getPublicIp(), is(dbCloudInfo.public_ip));
    assertThat(v2CloudInfo.getRegion(), is(dbCloudInfo.region));
    assertThat(v2CloudInfo.getRootVolume(), is(dbCloudInfo.root_volume));
    assertThat(v2CloudInfo.getSecondaryPrivateIp(), is(dbCloudInfo.secondary_private_ip));
    assertThat(v2CloudInfo.getSecondarySubnetId(), is(dbCloudInfo.secondary_subnet_id));
    assertThat(v2CloudInfo.getSubnetId(), is(dbCloudInfo.subnet_id));
    assertThat(v2CloudInfo.getUseTimeSync(), is(dbCloudInfo.useTimeSync));
  }

  private void validateXClusterInfo(
      XClusterInfo getxClusterInfo,
      com.yugabyte.yw.forms.UniverseDefinitionTaskParams.XClusterInfo xClusterInfo) {
    // TODO Auto-generated method stub
  }

  protected void validateUniverseEditSpec(
      UniverseEditSpec universeEditSpec,
      UniverseConfigureTaskParams v1EditParams,
      UniverseSpec v2dbUniverseSpec) {
    if (universeEditSpec.getExpectedUniverseVersion() == null) {
      assertThat(v1EditParams.expectedUniverseVersion, is(-1));
    } else {
      assertThat(
          universeEditSpec.getExpectedUniverseVersion(), is(v1EditParams.expectedUniverseVersion));
    }
    if (universeEditSpec.getNetworkingSpec() != null) {
      validateUniverseEditNetworkingSpec(
          universeEditSpec.getNetworkingSpec(), v1EditParams, v2dbUniverseSpec.getNetworkingSpec());
    }
    validateClustersEditSpec(
        universeEditSpec.getClusters(), v1EditParams.clusters, v2dbUniverseSpec.getClusters());
    if (universeEditSpec.getUniverseSettings() != null) {
      if (universeEditSpec.getUniverseSettings().getExpertMode() != null) {
        assertThat(
            getExpertMode(v1EditParams),
            is(universeEditSpec.getUniverseSettings().getExpertMode()));
      } else {
        Boolean currentExpert =
            v2dbUniverseSpec.getUniverseSettings() == null
                ? null
                : v2dbUniverseSpec.getUniverseSettings().getExpertMode();
        assertThat(getExpertMode(v1EditParams), is(currentExpert));
      }
    }
  }

  protected void validateClustersEditSpec(
      List<ClusterEditSpec> v2Clusters, List<Cluster> dbClusters, List<ClusterSpec> v2dbClusters) {
    assertThat(v2Clusters.size(), lessThanOrEqualTo(dbClusters.size()));
    UUID primaryClsUuid =
        dbClusters.stream()
            .filter(c -> c.clusterType.equals(ClusterType.PRIMARY))
            .map(c -> c.uuid)
            .findAny()
            .orElse(null);
    ClusterSpec v2Primary = null;
    if (primaryClsUuid != null) {
      v2Primary =
          v2dbClusters.stream()
              .filter(c -> c.getUuid().equals(primaryClsUuid))
              .findAny()
              .orElse(null);
    }
    for (ClusterEditSpec v2Cluster : v2Clusters) {
      Cluster dbCluster =
          dbClusters.stream()
              .filter(c -> c.uuid.equals(v2Cluster.getUuid()))
              .findAny()
              .orElseThrow();
      validateClusterEditSpec(v2Cluster, dbCluster, v2Primary);
    }
  }

  protected void validateClusterEditSpec(
      ClusterEditSpec v2Cluster, Cluster dbCluster, ClusterSpec v2Primary) {
    if (v2Cluster.getNumNodes() != null) {
      assertThat(v2Cluster.getNumNodes(), is(dbCluster.userIntent.numNodes));
    }
    if (v2Cluster.getNodeSpec() != null) {
      validateClusterNodeSpec(
          v2Cluster.getNodeSpec(), dbCluster.userIntent, v2Primary.getNodeSpec());
    }
    if (v2Cluster.getNetworkingSpec() != null
        && v2Cluster.getNetworkingSpec().getEnableExposingService() != null) {
      assertThat(
          v2Cluster.getNetworkingSpec().getEnableExposingService().getValue(),
          is(dbCluster.userIntent.enableExposingService.name()));
    }
    if (v2Cluster.getProviderSpec() != null) {
      validateProviderEditSpec(v2Cluster.getProviderSpec(), dbCluster);
    }
    if (v2Cluster.getProviderSpecs() != null && !v2Cluster.getProviderSpecs().isEmpty()) {
      validateProviderSpecs(
          v2Cluster.getProviderSpecs(), dbCluster.userIntent.providerSpecifications);
    }
    if (v2Cluster.getPlacementSpec() != null) {
      validatePlacementSpec(v2Cluster.getPlacementSpec(), dbCluster.placementInfo);
    }
    if (v2Cluster.getPartitionsSpec() != null && !v2Cluster.getPartitionsSpec().isEmpty()) {
      validateGeoPartitions(v2Cluster.getPartitionsSpec(), dbCluster);
    }
    if (v2Cluster.getInstanceTags() != null) {
      Map<String, String> v2PrimaryInstanceTags =
          v2Primary.getInstanceTags() != null ? v2Primary.getInstanceTags() : null;
      validateInstanceTags(
          v2Cluster.getInstanceTags(), dbCluster.userIntent.instanceTags, v2PrimaryInstanceTags);
    }
  }

  protected void validateProviderEditSpec(
      ClusterProviderEditSpec v2ProviderEditSpec, Cluster dbCluster) {
    if (v2ProviderEditSpec.getRegionList() != null) {
      assertThat(v2ProviderEditSpec.getRegionList(), is(dbCluster.userIntent.regionList));
    }
    if (v2ProviderEditSpec.getImageBundleUuid() != null) {
      assertThat(v2ProviderEditSpec.getImageBundleUuid(), is(dbCluster.userIntent.imageBundleUUID));
    }
    if (v2ProviderEditSpec.getAwsInstanceProfile() != null) {
      assertThat(v2ProviderEditSpec.getAwsInstanceProfile(), is(dbCluster.userIntent.awsArnString));
    }
  }

  protected void validateClusterAddSpec(
      ClusterAddSpec v2ClusterAddSpec, Cluster dbCluster, ClusterSpec v2PrimaryCluster) {
    if (v2ClusterAddSpec == null) {
      return;
    }
    validateClusterType(v2ClusterAddSpec.getClusterType(), dbCluster.clusterType);
    assertThat(v2ClusterAddSpec.getNumNodes(), is(dbCluster.userIntent.numNodes));
    if (v2ClusterAddSpec.getNodeSpec() != null) {
      validateClusterNodeSpec(
          v2ClusterAddSpec.getNodeSpec(), dbCluster.userIntent, v2PrimaryCluster.getNodeSpec());
    }
    assertThat(
        v2ClusterAddSpec.getProviderSpec().getRegionList(), is(dbCluster.userIntent.regionList));
    if (v2ClusterAddSpec.getPlacementSpec() != null) {
      validatePlacementSpec(v2ClusterAddSpec.getPlacementSpec(), dbCluster.placementInfo);
    }
    if (v2ClusterAddSpec.getInstanceTags() != null) {
      validateInstanceTags(
          v2ClusterAddSpec.getInstanceTags(),
          dbCluster.userIntent.instanceTags,
          v2PrimaryCluster.getInstanceTags());
    }
    if (v2ClusterAddSpec.getGflags() != null) {
      validateGFlags(
          v2ClusterAddSpec.getGflags(),
          dbCluster.userIntent.specificGFlags,
          v2PrimaryCluster.getGflags());
    }
  }

  private void validateClusterType(
      com.yugabyte.yba.v2.client.models.ClusterAddSpec.ClusterTypeEnum v2ClusterType,
      ClusterType v1ClusterType) {
    switch (v2ClusterType) {
      case READ_REPLICA:
        assertThat(v1ClusterType, is(ClusterType.ASYNC));
        break;
      case ADDON:
        assertThat(v1ClusterType, is(ClusterType.ADDON));
        break;
    }
  }

  private void validateUser(User v2User, Users dbUser) {
    if (v2User == null) {
      assertThat(dbUser, is(nullValue()));
      return;
    }
    validateUserSpec(v2User.getSpec(), dbUser);
    validateUserInfo(v2User.getInfo(), dbUser);
  }

  private void validateUserSpec(UserSpec spec, Users dbUser) {
    if (spec == null) {
      assertThat(dbUser, is(nullValue()));
      return;
    }
    assertThat(spec.getEmail(), is(dbUser.getEmail()));
    if (spec.getRole() == null) {
      assertThat(dbUser.getRole(), is(nullValue()));
    } else {
      assertThat(spec.getRole().getValue(), is(dbUser.getRole().name()));
    }
  }

  private void validateUserInfo(UserInfo info, Users dbUser) {
    if (info == null) {
      assertThat(dbUser, is(nullValue()));
      return;
    }
    assertThat(info.getCreationDate(), is(dbUser.getCreationDate()));
    assertThat(info.getCustomerUuid(), is(dbUser.getCustomerUUID()));
    assertThat(info.getIsPrimary(), is(dbUser.isPrimary()));
    assertThat(info.getLdapSpecifiedRole(), is(dbUser.isLdapSpecifiedRole()));
    assertThat(info.getTimezone(), is(dbUser.getTimezone()));
    assertThat(info.getUserType().getValue(), is(dbUser.getUserType().name()));
    assertThat(info.getUuid(), is(dbUser.getUuid()));
  }

  protected Boolean getExpertMode(Universe universe) {
    return getExpertMode(universe.getUniverseDetails());
  }

  protected Boolean getExpertMode(UniverseDefinitionTaskParams params) {
    if (params.universeSettings == null) {
      return null;
    }
    return params.universeSettings.expertMode;
  }
}
