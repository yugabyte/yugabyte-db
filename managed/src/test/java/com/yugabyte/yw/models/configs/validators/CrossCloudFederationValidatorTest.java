// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.models.configs.validators;

import static org.junit.Assert.assertThrows;
import static org.junit.Assert.assertTrue;

import com.yugabyte.yw.commissioner.Common.CloudType;
import com.yugabyte.yw.common.FakeDBApplication;
import com.yugabyte.yw.common.ModelFactory;
import com.yugabyte.yw.common.PlatformServiceException;
import com.yugabyte.yw.models.Customer;
import com.yugabyte.yw.models.Provider;
import com.yugabyte.yw.models.Universe;
import com.yugabyte.yw.models.helpers.CloudInfoInterface;
import com.yugabyte.yw.models.helpers.CrossCloudFederationTarget;
import com.yugabyte.yw.models.helpers.provider.AWSCloudInfo;
import com.yugabyte.yw.models.helpers.provider.GCPCloudInfo;
import com.yugabyte.yw.models.helpers.provider.OCICloudInfo;
import com.yugabyte.yw.models.helpers.provider.OnPremCloudInfo;
import java.util.Arrays;
import java.util.Collections;
import java.util.List;
import java.util.UUID;
import org.junit.Before;
import org.junit.Test;

/**
 * Federated-IAM target validation on the AWS, GCP and OCI providers. On-prem is covered by {@link
 * OnPremValidatorTest}; all four share one implementation, so an entry's format is judged the same
 * whichever provider carries it, while its target cloud must be one that provider can reach.
 */
public class CrossCloudFederationValidatorTest extends FakeDBApplication {

  private static final String AUDIENCE =
      "//iam.googleapis.com/projects/123456789/locations/global/workloadIdentityPools/p/"
          + "providers/prov";
  private static final String ROLE_ARN = "arn:aws:iam::123456789012:role/yb-s3-fed-role";

  private Customer customer;
  private Provider ociProvider;

  @Before
  public void setUp() {
    customer = ModelFactory.testCustomer();
    ociProvider = ModelFactory.ociProvider(customer);
  }

  private static CrossCloudFederationTarget target(
      CloudType targetCloud, String audience, String roleArn) {
    CrossCloudFederationTarget t = new CrossCloudFederationTarget();
    t.targetCloud = targetCloud;
    t.audience = audience;
    t.roleArn = roleArn;
    return t;
  }

  private Provider gcpProvider() {
    Provider provider = ModelFactory.gcpProvider(customer);
    GCPCloudInfo info = CloudInfoInterface.get(provider);
    info.setEnableFederatedIam(true);
    return provider;
  }

  private Provider awsProvider() {
    Provider provider = ModelFactory.awsProvider(customer);
    AWSCloudInfo info = CloudInfoInterface.get(provider);
    info.enableFederatedIam = true;
    return provider;
  }

  private String validateAndGetMessage(Provider provider, ProviderFieldsValidator validator) {
    PlatformServiceException e =
        assertThrows(PlatformServiceException.class, () -> validator.validate(provider));
    return e.getMessage();
  }

  /**
   * The bug this guards: the GCP validator used to read only the deprecated flat
   * federatedIamAudience/RoleArn, so a provider saved by the current UI - which sends
   * crossCloudFederationTargets and nothing flat - was rejected as "role ARN is missing".
   */
  @Test
  public void testGcpProviderAcceptsTargetList() {
    Provider provider = gcpProvider();
    GCPCloudInfo info = CloudInfoInterface.get(provider);
    info.setCrossCloudFederationTargets(
        Collections.singletonList(target(CloudType.aws, AUDIENCE, ROLE_ARN)));
    // Must not throw.
    app.injector().instanceOf(GCPProviderValidator.class).validate(provider);
  }

  @Test
  public void testAwsProviderAcceptsTargetList() {
    Provider provider = awsProvider();
    AWSCloudInfo info = CloudInfoInterface.get(provider);
    info.crossCloudFederationTargets =
        Collections.singletonList(target(CloudType.gcp, AUDIENCE, null));
    app.injector().instanceOf(AWSProviderValidator.class).validate(provider);
  }

  /** A GCP provider still accepts a provider configured before the target list existed. */
  @Test
  public void testGcpProviderAcceptsLegacyFlatFields() {
    Provider provider = gcpProvider();
    GCPCloudInfo info = CloudInfoInterface.get(provider);
    info.setFederatedIamAudience(AUDIENCE);
    info.setFederatedIamRoleArn(ROLE_ARN);
    app.injector().instanceOf(GCPProviderValidator.class).validate(provider);
  }

  @Test
  public void testGcpProviderRejectsEnabledWithNoTarget() {
    Provider provider = gcpProvider();
    String message =
        validateAndGetMessage(provider, app.injector().instanceOf(GCPProviderValidator.class));
    assertTrue(message, message.contains("no target is configured"));
  }

  /** An S3 target without a role to assume is unusable, on any provider. */
  @Test
  public void testAwsTargetWithoutRoleArnIsRejected() {
    Provider provider = gcpProvider();
    GCPCloudInfo info = CloudInfoInterface.get(provider);
    info.setCrossCloudFederationTargets(
        Collections.singletonList(target(CloudType.aws, AUDIENCE, null)));
    String message =
        validateAndGetMessage(provider, app.injector().instanceOf(GCPProviderValidator.class));
    assertTrue(message, message.contains("role ARN"));
  }

  @Test
  public void testMalformedAudienceIsRejected() {
    Provider provider = awsProvider();
    AWSCloudInfo info = CloudInfoInterface.get(provider);
    info.crossCloudFederationTargets =
        Collections.singletonList(target(CloudType.gcp, "not a valid audience!!", null));
    String message =
        validateAndGetMessage(provider, app.injector().instanceOf(AWSProviderValidator.class));
    assertTrue(message, message.contains("audience"));
  }

  @Test
  public void testDuplicateTargetCloudIsRejected() {
    Provider provider = awsProvider();
    AWSCloudInfo info = CloudInfoInterface.get(provider);
    info.crossCloudFederationTargets =
        Arrays.asList(target(CloudType.gcp, AUDIENCE, null), target(CloudType.gcp, AUDIENCE, null));
    String message =
        validateAndGetMessage(provider, app.injector().instanceOf(AWSProviderValidator.class));
    assertTrue(message, message.contains("Duplicate"));
  }

  /** A target the provider's own cloud cannot federate to is refused at save, not on each node. */
  @Test
  public void testTargetUnreachableFromProviderCloudIsRejected() {
    Provider provider = awsProvider();
    AWSCloudInfo info = CloudInfoInterface.get(provider);
    info.crossCloudFederationTargets =
        Collections.singletonList(target(CloudType.azu, AUDIENCE, null));
    String message =
        validateAndGetMessage(provider, app.injector().instanceOf(AWSProviderValidator.class));
    assertTrue(message, message.contains("azu on a provider for cloud aws"));
  }

  /**
   * With the feature off, nothing is inspected - the guard for every provider that exists today.
   */
  @Test
  public void testFederationDisabledIsNotValidated() {
    Provider provider = ModelFactory.gcpProvider(customer);
    GCPCloudInfo info = CloudInfoInterface.get(provider);
    info.setEnableFederatedIam(false);
    info.setCrossCloudFederationTargets(
        Collections.singletonList(target(CloudType.aws, "not a valid audience!!", null)));
    app.injector().instanceOf(GCPProviderValidator.class).validate(provider);
  }

  private static final String DOMAIN_URL = "https://idcs-abc123.identity.oraclecloud.com";

  /** The shared federation check only: OCIProviderValidator.validate also checks creds on OCI. */
  private void validateOci(
      boolean enabled, String domainUrl, CrossCloudFederationTarget... targets) {
    OCICloudInfo info = CloudInfoInterface.get(ociProvider);
    info.enableFederatedIam = enabled;
    info.ociIdentityDomainUrl = domainUrl;
    info.crossCloudFederationTargets = Arrays.asList(targets);
    app.injector()
        .instanceOf(OCIProviderValidator.class)
        .validateCrossCloudFederationTargets(ociProvider);
  }

  private void assertOciRejects(
      String expected, String domainUrl, CrossCloudFederationTarget... targets) {
    String message =
        assertThrows(PlatformServiceException.class, () -> validateOci(true, domainUrl, targets))
            .getMessage();
    assertTrue(message, message.contains(expected));
  }

  @Test
  public void testOciProviderAcceptsGcpTargetWithIdentityDomain() {
    // The OCI console shows the domain URL with the port, so a pasted value carries it.
    validateOci(true, DOMAIN_URL + ":443", target(CloudType.gcp, AUDIENCE, null));
  }

  @Test
  public void testYbaAudienceIsOnlyForAGcpTargetOfOciNodes() {
    CrossCloudFederationTarget gcs = target(CloudType.gcp, AUDIENCE, null);
    gcs.ybaAudience = AUDIENCE + "-yba";
    validateOci(true, DOMAIN_URL, gcs);
    gcs.ybaAudience = "not an audience!";
    assertOciRejects("ybaAudience is only for a gcp target", DOMAIN_URL, gcs);
    CrossCloudFederationTarget s3 = target(CloudType.aws, AUDIENCE, ROLE_ARN);
    s3.ybaAudience = AUDIENCE + "-yba";
    assertOciRejects("ybaAudience is only for a gcp target", DOMAIN_URL, s3);
    // An AWS provider's gcp entry is already usable by YBA, so it has no use for one.
    CrossCloudFederationTarget onAws = target(CloudType.gcp, AUDIENCE, null);
    onAws.ybaAudience = AUDIENCE + "-yba";
    Provider aws = ModelFactory.awsProvider(customer);
    AWSCloudInfo info = CloudInfoInterface.get(aws);
    info.enableFederatedIam = true;
    info.crossCloudFederationTargets = List.of(onAws);
    assertThrows(
        PlatformServiceException.class,
        () ->
            app.injector()
                .instanceOf(AWSProviderValidator.class)
                .validateCrossCloudFederationTargets(aws));
  }

  @Test
  public void testOciProviderAcceptsAwsTargetWithRole() {
    validateOci(true, DOMAIN_URL, target(CloudType.aws, AUDIENCE, ROLE_ARN));
    assertOciRejects(
        "role ARN for the aws target", DOMAIN_URL, target(CloudType.aws, AUDIENCE, null));
  }

  @Test
  public void testOciProviderRejectsWhatItsNodesCannotUse() {
    CrossCloudFederationTarget gcs = target(CloudType.gcp, AUDIENCE, null);
    assertOciRejects(
        "azu on a provider for cloud oci.", DOMAIN_URL, target(CloudType.azu, AUDIENCE, null));
    assertOciRejects(
        "can federate to only one target cloud",
        DOMAIN_URL,
        gcs,
        target(CloudType.aws, AUDIENCE, ROLE_ARN));
    assertOciRejects("no OCI identity domain URL is set", null, gcs);
    assertOciRejects("must be an https URL", DOMAIN_URL + "/oauth2/v1/token", gcs);
    assertOciRejects("no target is configured", DOMAIN_URL);
  }

  @Test
  public void testOnPremIdentityDomainUrlIsOptionalButMustBeWellFormed() {
    Provider onprem = ModelFactory.onpremProvider(customer);
    OnPremCloudInfo info = CloudInfoInterface.get(onprem);
    info.enableFederatedIam = true;
    info.crossCloudFederationTargets = Arrays.asList(target(CloudType.gcp, AUDIENCE, null));
    app.injector().instanceOf(OnPremValidator.class).validateCrossCloudFederationTargets(onprem);
    info.ociIdentityDomainUrl = DOMAIN_URL;
    app.injector().instanceOf(OnPremValidator.class).validateCrossCloudFederationTargets(onprem);
    info.ociIdentityDomainUrl = DOMAIN_URL + "/oauth2/v1/token";
    String message =
        assertThrows(
                PlatformServiceException.class,
                () ->
                    app.injector()
                        .instanceOf(OnPremValidator.class)
                        .validateCrossCloudFederationTargets(onprem))
            .getMessage();
    assertTrue(message, message.contains("must be an https URL"));
  }

  @Test
  public void testOciUrlIsRefusedOnProviderBackingAwsNodes() {
    Provider onprem = ModelFactory.onpremProvider(customer);
    Universe universe =
        ModelFactory.createUniverse(
            "aws-nodes", UUID.randomUUID(), customer.getId(), CloudType.onprem, null, null, true);
    Provider existing = Provider.getOrBadRequest(onprem.getUuid());
    OnPremCloudInfo info = CloudInfoInterface.get(onprem);
    info.enableFederatedIam = true;
    info.crossCloudFederationTargets = Arrays.asList(target(CloudType.gcp, AUDIENCE, null));
    info.ociIdentityDomainUrl = DOMAIN_URL;
    OnPremValidator validator = app.injector().instanceOf(OnPremValidator.class);
    validator.validate(onprem, existing);

    Universe.saveDetails(
        universe.getUniverseUUID(),
        u -> u.getNodes().forEach(n -> n.cloudInfo.physicalCloud = CloudType.aws.name()));
    String message =
        assertThrows(PlatformServiceException.class, () -> validator.validate(onprem, existing))
            .getMessage();
    assertTrue(message, message.contains("nodes running on AWS"));
  }

  @Test
  public void testOciProviderWithFederationOffIsNotValidated() {
    validateOci(false, "not a url", target(CloudType.aws, "bad audience!!", null));
  }
}
