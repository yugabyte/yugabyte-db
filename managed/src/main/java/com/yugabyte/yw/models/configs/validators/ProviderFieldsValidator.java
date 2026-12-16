// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.models.configs.validators;

import static play.mvc.Http.Status.BAD_REQUEST;

import com.fasterxml.jackson.databind.JsonNode;
import com.fasterxml.jackson.databind.node.ArrayNode;
import com.google.common.collect.SetMultimap;
import com.google.inject.Inject;
import com.yugabyte.yw.commissioner.Common.CloudType;
import com.yugabyte.yw.common.BeanValidator;
import com.yugabyte.yw.common.PlatformServiceException;
import com.yugabyte.yw.common.certmgmt.CertificateHelper;
import com.yugabyte.yw.common.config.RuntimeConfGetter;
import com.yugabyte.yw.models.AccessKey;
import com.yugabyte.yw.models.AvailabilityZone;
import com.yugabyte.yw.models.Customer;
import com.yugabyte.yw.models.Provider;
import com.yugabyte.yw.models.helpers.BaseBeanValidator;
import com.yugabyte.yw.models.helpers.CloudInfoInterface;
import com.yugabyte.yw.models.helpers.CrossCloudFederationDirections;
import com.yugabyte.yw.models.helpers.CrossCloudFederationTarget;
import java.util.HashSet;
import java.util.List;
import java.util.Objects;
import java.util.Set;
import java.util.concurrent.TimeUnit;
import javax.annotation.Nullable;
import lombok.extern.slf4j.Slf4j;
import org.apache.commons.collections4.CollectionUtils;
import org.apache.commons.lang3.StringUtils;

@Slf4j
public abstract class ProviderFieldsValidator extends BaseBeanValidator {

  private static final long PROCESS_WAIT_TIMEOUT_MILLIS = 5000L;

  private final RuntimeConfGetter runtimeConfGetter;

  private final String VALIDATION_ERROR_SOURCE = "providerValidation";

  @Inject
  public ProviderFieldsValidator(BeanValidator beanValidator, RuntimeConfGetter runtimeConfGetter) {
    super(beanValidator);
    this.runtimeConfGetter = runtimeConfGetter;
  }

  protected void throwBeanProviderValidatorError(
      String fieldName, String exceptionMsg, JsonNode requestJson) {
    throwBeanValidatorError(fieldName, exceptionMsg, VALIDATION_ERROR_SOURCE, requestJson);
  }

  protected void throwMultipleProviderValidatorError(
      SetMultimap<String, String> errorsMap, JsonNode requestJson) {
    throwMultipleBeanValidatorError(errorsMap, VALIDATION_ERROR_SOURCE, requestJson);
  }

  /**
   * Validates every configured cross-cloud federation target on its own: a provider may carry
   * several, and having one usable entry does not excuse a malformed other. Shared by every
   * provider type, so an entry's format is judged the same on each; its target cloud must be one
   * the provider's cloud can reach. Validating at save keeps a bad value from failing later on
   * every node in ManageCloudFederation.
   *
   * <p>Reads the raw configured targets rather than {@link
   * CloudInfoInterface#getCrossCloudFederationTargets}, which filters unusable entries out - that
   * is exactly what has to be reported here.
   */
  protected void validateCrossCloudFederationTargets(Provider provider) {
    CloudInfoInterface info = CloudInfoInterface.get(provider);
    if (info == null || !info.isFederatedIamEnabled()) {
      return;
    }
    List<CrossCloudFederationTarget> targets = info.getEffectiveFederationTargets();
    if (targets.isEmpty()) {
      throwBeanProviderValidatorError(
          "FEDERATED_IAM",
          "Federated IAM is enabled but no target is configured. Add a crossCloudFederationTargets"
              + " entry per storage cloud this provider's nodes must reach.",
          null);
    }
    CloudType providerCloud = provider.getCloudCode();
    Set<CloudType> supportedTargets =
        CrossCloudFederationDirections.configurableTargets(providerCloud);
    Set<CloudType> seen = new HashSet<>();
    for (CrossCloudFederationTarget target : targets) {
      if (target.targetCloud == null || !supportedTargets.contains(target.targetCloud)) {
        throwBeanProviderValidatorError(
            "FEDERATED_IAM_TARGET_CLOUD",
            String.format(
                "Unsupported federated IAM target cloud %s on a provider for cloud %s. Supported:"
                    + " %s.",
                target.targetCloud, providerCloud, supportedTargets),
            null);
      }
      // One entry per cloud: two would make "the settings for reaching S3" ambiguous, and the
      // node picks its entry by target cloud alone.
      if (!seen.add(target.targetCloud)) {
        throwBeanProviderValidatorError(
            "FEDERATED_IAM_TARGET_CLOUD",
            String.format("Duplicate federated IAM target for cloud %s.", target.targetCloud),
            null);
      }
      if (!CrossCloudFederationTarget.isValidAudience(target.audience)) {
        throwBeanProviderValidatorError(
            "FEDERATED_IAM_AUDIENCE",
            String.format(
                "Federated IAM audience for target %s is missing or contains unsupported"
                    + " characters.",
                target.targetCloud),
            null);
      }
      if (StringUtils.isNotBlank(target.ybaAudience)
          && (target.targetCloud != CloudType.gcp
              || !CloudInfoInterface.isGcpTargetForOciNodes(provider)
              || !CrossCloudFederationTarget.isValidGcpAudience(target.ybaAudience))) {
        throwBeanProviderValidatorError(
            "FEDERATED_IAM_AUDIENCE",
            "ybaAudience is only for a gcp target on a provider for OCI nodes, and must name the"
                + " workload identity pool provider that admits YBA.",
            null);
      }
      // Reaching S3 is only possible with a role to assume, so a half-configured entry is an
      // error rather than something to quietly ignore.
      if (target.targetCloud == CloudType.aws
          && !CrossCloudFederationTarget.isValidRoleArn(target.roleArn)) {
        throwBeanProviderValidatorError(
            "FEDERATED_IAM_ROLE_ARN",
            "Federated IAM role ARN for the aws target is missing or malformed. Expected"
                + " arn:aws:iam::<12-digit-account>:role/<role-name>.",
            null);
      }
    }
    // A cloud provider's nodes all run on its cloud and hold one set of federation artifacts, so
    // two targets they can reach would fail every node in ManageCloudFederation. An on-prem
    // provider spans clouds, so each node takes the one its own cloud reaches.
    if (providerCloud != CloudType.onprem) {
      long reachable =
          targets.stream()
              .filter(t -> CrossCloudFederationDirections.isSupported(providerCloud, t.targetCloud))
              .count();
      if (reachable > 1) {
        throwBeanProviderValidatorError(
            "FEDERATED_IAM_TARGET_CLOUD",
            String.format(
                "Nodes on cloud %s can federate to only one target cloud, but %d are configured."
                    + " Keep one.",
                providerCloud, reachable),
            null);
      }
    }
    validateOciIdentityDomainUrl(provider);
  }

  /**
   * An OCI provider needs a well-formed identity domain URL to federate; an on-prem one may set
   * one, and it must be well formed.
   */
  private void validateOciIdentityDomainUrl(Provider provider) {
    String url = CloudInfoInterface.getOciIdentityDomainUrl(provider);
    if (url == null && provider.getCloudCode() != CloudType.oci) {
      return;
    }
    if (url == null) {
      throwBeanProviderValidatorError(
          "OCI_IDENTITY_DOMAIN_URL",
          "Federated IAM is enabled but no OCI identity domain URL is set. Nodes on OCI exchange"
              + " their identity at that domain to reach other clouds.",
          null);
    }
    if (!CrossCloudFederationTarget.isValidOciIdentityDomainUrl(url)) {
      throwBeanProviderValidatorError(
          "OCI_IDENTITY_DOMAIN_URL",
          "The OCI identity domain URL must be an https URL with only a host, for example"
              + " https://idcs-<id>.identity.oraclecloud.com, with no path or trailing slash.",
          null);
    }
  }

  /**
   * Validates {@code provider}, plus the checks that depend on the provider as it is saved: {@code
   * existingProvider}, which an edit passes and a create passes as null.
   */
  public void validate(Provider provider, @Nullable Provider existingProvider) {
    validate(provider);
    validateGcpFederationAudience(provider, existingProvider);
    validateOciUrlOnProviderWithAwsNodes(provider, existingProvider);
  }

  /**
   * Setting the OCI identity domain URL declares the gcp audience to be for OCI nodes, which AWS
   * nodes cannot use, so it is refused while the provider backs a node recorded as running on AWS.
   */
  private void validateOciUrlOnProviderWithAwsNodes(
      Provider provider, @Nullable Provider existingProvider) {
    if (existingProvider == null
        || provider.getCloudCode() != CloudType.onprem
        || CloudInfoInterface.getOciIdentityDomainUrl(provider) == null
        || CloudInfoInterface.getOciIdentityDomainUrl(existingProvider) != null) {
      return;
    }
    boolean hasAwsNodes =
        Customer.get(provider.getCustomerUUID())
            .getUniversesForProvider(provider.getUuid())
            .stream()
            .flatMap(u -> u.getNodes().stream())
            .anyMatch(
                n -> n.cloudInfo != null && CloudType.aws.name().equals(n.cloudInfo.physicalCloud));
    if (hasAwsNodes) {
      throwBeanProviderValidatorError(
          "OCI_IDENTITY_DOMAIN_URL",
          "OCI identity domain URL cannot be set: the provider has nodes running on AWS, which"
              + " cannot use a gcp target that is for OCI nodes. Use a separate provider for the"
              + " OCI nodes.",
          null);
    }
  }

  /**
   * A gcp audience must name the workload identity pool provider, the only form STS takes; any
   * other is refused only once a backup runs. An edit keeps the gcp audience the provider is saved
   * with, so that edits of its other fields, which an in-use provider still takes, are not refused
   * for it.
   */
  private void validateGcpFederationAudience(
      Provider provider, @Nullable Provider existingProvider) {
    CloudInfoInterface info = CloudInfoInterface.get(provider);
    if (info == null || !info.isFederatedIamEnabled()) {
      return;
    }
    String savedAudience = gcpAudienceOf(existingProvider);
    for (CrossCloudFederationTarget target : info.getEffectiveFederationTargets()) {
      if (target != null
          && target.targetCloud == CloudType.gcp
          && !CrossCloudFederationTarget.isValidGcpAudience(target.audience)
          && !Objects.equals(target.audience, savedAudience)) {
        throwBeanProviderValidatorError(
            "FEDERATED_IAM_AUDIENCE",
            "Federated IAM audience for target gcp must name the workload identity pool provider:"
                + " //iam.googleapis.com/projects/<project-number>/locations/global/"
                + "workloadIdentityPools/<pool>/providers/<provider>.",
            null);
      }
    }
  }

  /**
   * The gcp audience {@code provider} uses: null for a create, and for a provider saved with
   * federation off, whose targets were never checked and are not in use.
   */
  @Nullable
  private static String gcpAudienceOf(@Nullable Provider provider) {
    CloudInfoInterface info = provider == null ? null : CloudInfoInterface.get(provider);
    if (info == null || !info.isFederatedIamEnabled()) {
      return null;
    }
    return info.getEffectiveFederationTargets().stream()
        .filter(t -> t != null && t.targetCloud == CloudType.gcp && t.audience != null)
        .map(t -> t.audience)
        .findFirst()
        .orElse(null);
  }

  public boolean validateNTPServers(List<String> ntpServers) {
    for (int i = 0; i < Math.min(getNtpServerValidateCount(), ntpServers.size()); i++) {
      validateNTPServer(ntpServers.get(i));
    }
    return true;
  }

  /**
   * Validates the first {@code yb.provider.validate_ntp_server_count} NTP servers and keys a
   * failure to that server's entry in {@code processedJson}.
   */
  public void validateNtpServers(
      Provider provider, JsonNode processedJson, SetMultimap<String, String> validationErrorsMap) {
    if (provider.getDetails() == null
        || CollectionUtils.isEmpty(provider.getDetails().ntpServers)) {
      return;
    }
    List<String> ntpServers = provider.getDetails().ntpServers;
    JsonNode ntpArrayJson = processedJson.get("details").get("ntpServers");
    for (int i = 0; i < Math.min(getNtpServerValidateCount(), ntpServers.size()); i++) {
      try {
        validateNTPServer(ntpServers.get(i));
      } catch (PlatformServiceException e) {
        validationErrorsMap.put(ntpArrayJson.get(i).get("jsonPath").asText(), e.getMessage());
      }
    }
  }

  private int getNtpServerValidateCount() {
    return runtimeConfGetter.getStaticConf().getInt("yb.provider.validate_ntp_server_count");
  }

  private void validateNTPServer(String ntpServer) {
    if (StringUtils.isEmpty(ntpServer)) {
      return;
    }
    try {
      Process process = Runtime.getRuntime().exec("nc -zvu " + ntpServer + " 123");
      process.waitFor(PROCESS_WAIT_TIMEOUT_MILLIS, TimeUnit.MILLISECONDS);
      if (process.exitValue() != 0) {
        throw new PlatformServiceException(
            BAD_REQUEST, "Could not reach ntp server:  " + ntpServer);
      }
    } catch (Exception e) {
      log.error("Error: ", e);
      throw new PlatformServiceException(BAD_REQUEST, e.getMessage());
    }
  }

  public void validatePrivateKey(List<AccessKey> allAccessKeys) {
    for (AccessKey accessKey : allAccessKeys) {
      String privateKeyContent = accessKey.getKeyInfo().sshPrivateKeyContent;
      if (!CertificateHelper.isValidRsaKey(privateKeyContent)) {
        throw new PlatformServiceException(BAD_REQUEST, "Please provide a valid RSA key");
      }
    }
  }

  public void validatePrivateKeys(
      Provider provider, JsonNode processedJson, SetMultimap<String, String> validationErrorsMap) {
    if (provider.getAllAccessKeys() != null && provider.getAllAccessKeys().size() > 0) {
      ArrayNode accessKeysJson = (ArrayNode) processedJson.get("allAccessKeys");
      int keyIndex = 0;
      for (AccessKey accessKey : provider.getAllAccessKeys()) {
        // KeyInfo omits null fields from JSON, so a key sent without content has no leaf node.
        JsonNode contentJson =
            accessKeysJson.get(keyIndex).path("keyInfo").path("sshPrivateKeyContent");
        String keyJsonPath =
            contentJson.has("jsonPath")
                ? contentJson.get("jsonPath").asText()
                : String.format("$.allAccessKeys[%d].keyInfo.sshPrivateKeyContent", keyIndex);
        keyIndex++;
        String privateKeyContent = accessKey.getKeyInfo().sshPrivateKeyContent;
        if (!CertificateHelper.isValidRsaKey(privateKeyContent)) {
          validationErrorsMap.put(keyJsonPath, "Not a valid RSA key!");
        }
      }
    }
  }

  public abstract void validate(Provider provider);

  public abstract void validate(AvailabilityZone zone);
}
