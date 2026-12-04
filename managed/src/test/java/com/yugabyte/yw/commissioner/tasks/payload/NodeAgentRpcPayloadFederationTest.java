// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.commissioner.tasks.payload;

import static org.junit.Assert.assertEquals;
import static org.junit.Assert.assertFalse;
import static org.junit.Assert.assertThrows;
import static org.junit.Assert.assertTrue;

import com.yugabyte.yw.commissioner.Common.CloudType;
import com.yugabyte.yw.common.FakeDBApplication;
import com.yugabyte.yw.common.ModelFactory;
import com.yugabyte.yw.models.Provider;
import com.yugabyte.yw.models.helpers.CloudInfoInterface;
import com.yugabyte.yw.models.helpers.CrossCloudFederationTarget;
import com.yugabyte.yw.models.helpers.provider.OCICloudInfo;
import com.yugabyte.yw.nodeagent.ConfigureCloudFederationInput;
import com.yugabyte.yw.nodeagent.ConfigureCloudFederationInput.CloudProvider;
import org.junit.Before;
import org.junit.Test;

/** The direction-dependent part of the node-agent federation input. */
public class NodeAgentRpcPayloadFederationTest extends FakeDBApplication {

  private static final String AUDIENCE =
      "//iam.googleapis.com/projects/1/locations/global/workloadIdentityPools/p/providers/a";
  private static final String ROLE_ARN = "arn:aws:iam::123456789012:role/yb-s3-fed-role";
  private static final String DOMAIN_URL = "https://idcs-abc123.identity.oraclecloud.com";
  private static final CrossCloudFederationTarget GCS =
      CrossCloudFederationTarget.of(CloudType.gcp, AUDIENCE, null);
  private static final CrossCloudFederationTarget S3 =
      CrossCloudFederationTarget.of(CloudType.aws, AUDIENCE, ROLE_ARN);

  // An OCI provider with an identity domain; only a node on OCI reads it.
  private Provider provider;

  @Before
  public void setUp() {
    provider = ModelFactory.ociProvider(ModelFactory.testCustomer());
    setIdentityDomain(DOMAIN_URL);
  }

  private void setIdentityDomain(String url) {
    ((OCICloudInfo) CloudInfoInterface.get(provider)).ociIdentityDomainUrl = url;
  }

  private ConfigureCloudFederationInput apply(CloudType source, CrossCloudFederationTarget target) {
    ConfigureCloudFederationInput.Builder builder = ConfigureCloudFederationInput.newBuilder();
    NodeAgentRpcPayload.applyFederationDirection(builder, provider, source, target);
    return builder.build();
  }

  private void assertFails(String expected, CloudType source, CrossCloudFederationTarget target) {
    String message = assertThrows(RuntimeException.class, () -> apply(source, target)).getMessage();
    assertTrue(message, message.contains(expected));
  }

  @Test
  public void testOciNodeReachingGcsCarriesTheTrimmedIdentityDomain() {
    setIdentityDomain("  " + DOMAIN_URL + "  ");
    ConfigureCloudFederationInput input = apply(CloudType.oci, GCS);
    assertEquals(CloudProvider.OCI, input.getSourceCloud());
    assertEquals(CloudProvider.GCP, input.getTargetCloud());
    assertEquals(AUDIENCE, input.getGcs().getAudience());
    assertTrue(input.hasOciSource());
    assertEquals(DOMAIN_URL, input.getOciSource().getIdentityDomainUrl());
  }

  @Test
  public void testAwsAndGcpNodesAreUnchangedAndCarryNoOciSource() {
    ConfigureCloudFederationInput gcs = apply(CloudType.aws, GCS);
    assertEquals(CloudProvider.AWS, gcs.getSourceCloud());
    assertEquals(CloudProvider.GCP, gcs.getTargetCloud());
    assertEquals(AUDIENCE, gcs.getGcs().getAudience());
    assertFalse(gcs.hasOciSource());

    ConfigureCloudFederationInput s3 = apply(CloudType.gcp, S3);
    assertEquals(CloudProvider.GCP, s3.getSourceCloud());
    assertEquals(CloudProvider.AWS, s3.getTargetCloud());
    assertEquals(ROLE_ARN, s3.getS3().getRoleArn());
    assertEquals(AUDIENCE, s3.getS3().getAudience());
    assertFalse(s3.getS3().getProfileName().isEmpty());
    assertFalse(s3.hasOciSource());
  }

  @Test
  public void testUnsupportedOrIncompleteInputFails() {
    assertFails("from oci to aws is not supported", CloudType.oci, S3);
    CrossCloudFederationTarget ociStorage =
        CrossCloudFederationTarget.of(CloudType.oci, AUDIENCE, null);
    assertFails("from aws to oci is not supported", CloudType.aws, ociStorage);
    assertFails("from gcp to oci is not supported", CloudType.gcp, ociStorage);
    CrossCloudFederationTarget noAudience = CrossCloudFederationTarget.of(CloudType.gcp, "", null);
    assertFails("audience is required", CloudType.oci, noAudience);
    CrossCloudFederationTarget noRole =
        CrossCloudFederationTarget.of(CloudType.aws, AUDIENCE, null);
    assertFails("role ARN and audience are required", CloudType.gcp, noRole);
    // Without the domain an OCI node cannot get an identity.
    for (String missing : new String[] {null, "", "   "}) {
      setIdentityDomain(missing);
      assertFails("identity domain URL", CloudType.oci, GCS);
    }
  }
}
