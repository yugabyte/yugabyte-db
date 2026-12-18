// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.cloud.oci;

import static play.mvc.Http.Status.BAD_REQUEST;
import static play.mvc.Http.Status.CONFLICT;
import static play.mvc.Http.Status.NOT_FOUND;

import com.fasterxml.jackson.databind.node.ObjectNode;
import com.google.inject.Inject;
import com.oracle.bmc.auth.AbstractAuthenticationDetailsProvider;
import com.oracle.bmc.auth.InstancePrincipalsAuthenticationDetailsProvider;
import com.oracle.bmc.auth.SimpleAuthenticationDetailsProvider;
import com.oracle.bmc.core.ComputeClient;
import com.oracle.bmc.core.VirtualNetworkClient;
import com.oracle.bmc.core.model.CapacityReservationInstanceSummary;
import com.oracle.bmc.core.model.ComputeCapacityReservation;
import com.oracle.bmc.core.model.ComputeCapacityReservationSummary;
import com.oracle.bmc.core.model.CreateComputeCapacityReservationDetails;
import com.oracle.bmc.core.model.Image;
import com.oracle.bmc.core.model.InstanceReservationConfig;
import com.oracle.bmc.core.model.InstanceReservationConfigDetails;
import com.oracle.bmc.core.model.InstanceReservationShapeConfigDetails;
import com.oracle.bmc.core.model.Subnet;
import com.oracle.bmc.core.model.UpdateInstanceDetails;
import com.oracle.bmc.core.model.Vcn;
import com.oracle.bmc.core.requests.CreateComputeCapacityReservationRequest;
import com.oracle.bmc.core.requests.DeleteComputeCapacityReservationRequest;
import com.oracle.bmc.core.requests.GetComputeCapacityReservationRequest;
import com.oracle.bmc.core.requests.GetImageRequest;
import com.oracle.bmc.core.requests.GetSubnetRequest;
import com.oracle.bmc.core.requests.GetVcnRequest;
import com.oracle.bmc.core.requests.ListComputeCapacityReservationInstanceShapesRequest;
import com.oracle.bmc.core.requests.ListComputeCapacityReservationInstancesRequest;
import com.oracle.bmc.core.requests.ListComputeCapacityReservationsRequest;
import com.oracle.bmc.core.requests.UpdateInstanceRequest;
import com.oracle.bmc.core.responses.GetComputeCapacityReservationResponse;
import com.oracle.bmc.core.responses.ListComputeCapacityReservationInstanceShapesResponse;
import com.oracle.bmc.core.responses.ListComputeCapacityReservationInstancesResponse;
import com.oracle.bmc.core.responses.ListComputeCapacityReservationsResponse;
import com.oracle.bmc.dns.DnsClient;
import com.oracle.bmc.dns.model.Zone;
import com.oracle.bmc.dns.requests.GetZoneRequest;
import com.oracle.bmc.identity.IdentityClient;
import com.oracle.bmc.identity.model.AvailabilityDomain;
import com.oracle.bmc.identity.requests.ListAvailabilityDomainsRequest;
import com.oracle.bmc.identity.requests.ListRegionsRequest;
import com.oracle.bmc.model.BmcException;
import com.yugabyte.yw.cloud.CloudAPI;
import com.yugabyte.yw.common.PlatformServiceException;
import com.yugabyte.yw.common.config.GlobalConfKeys;
import com.yugabyte.yw.common.config.RuntimeConfGetter;
import com.yugabyte.yw.models.AvailabilityZone;
import com.yugabyte.yw.models.InstanceType;
import com.yugabyte.yw.models.Provider;
import com.yugabyte.yw.models.Region;
import com.yugabyte.yw.models.helpers.NLBHealthCheckConfiguration;
import com.yugabyte.yw.models.helpers.NodeID;
import com.yugabyte.yw.models.helpers.provider.OCICloudInfo;
import java.io.ByteArrayInputStream;
import java.nio.charset.StandardCharsets;
import java.util.ArrayList;
import java.util.HashSet;
import java.util.List;
import java.util.Map;
import java.util.Set;
import java.util.UUID;
import java.util.function.Function;
import java.util.stream.Collectors;
import javax.annotation.Nullable;
import lombok.extern.slf4j.Slf4j;
import org.apache.commons.lang3.StringUtils;

@Slf4j
public class OCICloudImpl implements CloudAPI {

  public static final String OCI_AUTH_TYPE = "OCI_AUTH_TYPE";
  public static final String OCI_TENANCY_ID = "OCI_TENANCY_ID";
  public static final String OCI_USER_ID = "OCI_USER_ID";
  public static final String OCI_FINGERPRINT = "OCI_FINGERPRINT";
  public static final String OCI_PRIVATE_KEY_CONTENT = "OCI_PRIVATE_KEY_CONTENT";
  public static final String OCI_REGION = "OCI_REGION";
  public static final String OCI_COMPARTMENT_ID = "OCI_COMPARTMENT_ID";

  // Set by DoCapacityReservation on every reservation it creates.
  private static final String UNIVERSE_UUID_TAG = "universe-uuid";

  @Inject private RuntimeConfGetter runtimeConfGetter;

  @Override
  public Map<String, Set<String>> offeredZonesByInstanceType(
      Provider provider, Map<Region, Set<String>> azByRegionMap, Set<String> instanceTypesFilter) {
    Set<String> azs =
        azByRegionMap.values().stream().flatMap(Set::stream).collect(Collectors.toSet());
    return instanceTypesFilter.stream().collect(Collectors.toMap(Function.identity(), i -> azs));
  }

  @Override
  public boolean isValidCreds(Provider provider) {
    try {
      if (provider.getDetails() == null
          || provider.getDetails().getCloudInfo() == null
          || provider.getDetails().getCloudInfo().getOci() == null) {
        log.error("OCI cloud info not configured for provider");
        return false;
      }

      OCICloudInfo ociCloudInfo = provider.getDetails().getCloudInfo().getOci();
      Map<String, String> envVars = ociCloudInfo.getEnvVars();

      if (envVars == null || envVars.isEmpty()) {
        log.error("OCI environment variables not configured for provider");
        return false;
      }

      if (StringUtils.isEmpty(envVars.get(OCI_COMPARTMENT_ID))
          || StringUtils.isEmpty(envVars.get(OCI_REGION))) {
        log.error("OCI_COMPARTMENT_ID and OCI_REGION are required");
        return false;
      }

      if (ociCloudInfo.usesInstancePrincipal()) {
        if (!validateInstancePrincipalCredentials(envVars, provider.getName())) {
          return false;
        }
      } else {
        List<String> requiredApiKeyFields =
            List.of(
                OCI_TENANCY_ID,
                OCI_USER_ID,
                OCI_FINGERPRINT,
                OCI_COMPARTMENT_ID,
                OCI_REGION,
                OCI_PRIVATE_KEY_CONTENT);
        for (String key : requiredApiKeyFields) {
          if (StringUtils.isEmpty(envVars.get(key))) {
            log.error("{} is not configured", key);
            return false;
          }
        }

        if (!validateApiKeyCredentials(envVars, provider.getName())) {
          return false;
        }
      }

      log.info("OCI credentials validation successful for provider: {}", provider.getName());
      return true;

    } catch (Exception e) {
      log.error("Error validating OCI credentials for provider: {}", provider.getName(), e);
      return false;
    }
  }

  /**
   * Looks up a VCN by OCID in the given region. Throws NOT_FOUND when OCI reports the VCN does not
   * exist, and BAD_REQUEST for other lookup failures.
   */
  public Vcn getVcnOrBadRequest(Provider provider, Region region) {
    String vcnId = region.getVnetName();
    try (VirtualNetworkClient networkClient = getVirtualNetworkClient(provider, region.getCode())) {
      return networkClient.getVcn(GetVcnRequest.builder().vcnId(vcnId).build()).getVcn();
    } catch (PlatformServiceException e) {
      throw e;
    } catch (BmcException e) {
      throw wrapLookupFailure(e, "VCN", vcnId);
    } catch (Exception e) {
      log.error("Unexpected error looking up OCI VCN {}: ", vcnId, e);
      throw new PlatformServiceException(
          BAD_REQUEST, OCIErrorFormatter.userMessage("VCN details extraction failed", e));
    }
  }

  /**
   * Looks up a subnet by OCID in the given region. Throws NOT_FOUND when OCI reports the subnet
   * does not exist, and BAD_REQUEST for other lookup failures.
   */
  public Subnet getSubnetOrBadRequest(Provider provider, Region region, String subnetId) {
    try (VirtualNetworkClient networkClient = getVirtualNetworkClient(provider, region.getCode())) {
      return networkClient
          .getSubnet(GetSubnetRequest.builder().subnetId(subnetId).build())
          .getSubnet();
    } catch (PlatformServiceException e) {
      throw e;
    } catch (BmcException e) {
      throw wrapLookupFailure(e, "Subnet", subnetId);
    } catch (Exception e) {
      log.error("Unexpected error looking up OCI subnet {}: ", subnetId, e);
      throw new PlatformServiceException(
          BAD_REQUEST, OCIErrorFormatter.userMessage("Subnet details extraction failed", e));
    }
  }

  /**
   * Looks up an image by OCID in the given region. Throws NOT_FOUND when OCI reports the image does
   * not exist, and BAD_REQUEST for other lookup failures.
   */
  public Image getImageOrBadRequest(Provider provider, String regionCode, String imageId) {
    try (ComputeClient computeClient = getComputeClient(provider, regionCode)) {
      return computeClient.getImage(GetImageRequest.builder().imageId(imageId).build()).getImage();
    } catch (PlatformServiceException e) {
      throw e;
    } catch (BmcException e) {
      throw wrapLookupFailure(e, "Image", imageId);
    } catch (Exception e) {
      log.error("Unexpected error looking up OCI image {}: ", imageId, e);
      throw new PlatformServiceException(
          BAD_REQUEST, OCIErrorFormatter.userMessage("Image details extraction failed", e));
    }
  }

  /**
   * Returns the OCID of the Marketplace image that a custom image was built from, following base
   * image links through intermediate custom images. Returns null if the chain ends at a platform
   * image or at an image with no base. Throws NOT_FOUND if a base image no longer exists or is not
   * accessible, in which case the origin is unknown.
   */
  @Nullable
  public String getMarketplaceBaseImageId(Provider provider, String regionCode, Image image) {
    Set<String> visited = new HashSet<>();
    String baseImageId = image.getBaseImageId();
    while (StringUtils.isNotBlank(baseImageId) && visited.add(baseImageId)) {
      Image baseImage = getImageOrBadRequest(provider, regionCode, baseImageId);
      switch (OCICloudUtil.getImageType(baseImage)) {
        case MARKETPLACE:
          return baseImageId;
        case PLATFORM:
          return null;
        default:
          baseImageId = baseImage.getBaseImageId();
      }
    }
    return null;
  }

  /**
   * Looks up a DNS zone by OCID in the provider's region. OCI answers both "no such zone" and "not
   * authorized" with a 404, so the not-found message names both possibilities.
   */
  public Zone getDnsZoneOrBadRequest(Provider provider, String zoneId) {
    OCICloudInfo ociCloudInfo = requireOciCloudInfo(provider);
    try (DnsClient dnsClient = getDnsClient(provider, ociCloudInfo.ociRegion)) {
      return dnsClient.getZone(GetZoneRequest.builder().zoneNameOrId(zoneId).build()).getZone();
    } catch (PlatformServiceException e) {
      throw e;
    } catch (BmcException e) {
      if (e.getStatusCode() == NOT_FOUND) {
        throw new PlatformServiceException(
            NOT_FOUND,
            OCIErrorFormatter.logAndShorten(
                "DNS zone not found, or the provider credentials are not authorized to read it: "
                    + zoneId,
                e));
      }
      throw new PlatformServiceException(
          BAD_REQUEST,
          OCIErrorFormatter.logAndShorten("DNS zone details extraction failed for " + zoneId, e));
    } catch (Exception e) {
      log.error("Unexpected error looking up OCI DNS zone {}: ", zoneId, e);
      throw new PlatformServiceException(
          BAD_REQUEST, OCIErrorFormatter.userMessage("DNS zone details extraction failed", e));
    }
  }

  /** Builds a DnsClient authenticated with the provider credentials. Package-visible for tests. */
  DnsClient getDnsClient(Provider provider, String regionCode) {
    OCICloudInfo ociCloudInfo = requireOciCloudInfo(provider);
    AbstractAuthenticationDetailsProvider authProvider = buildAuthProvider(ociCloudInfo);
    com.oracle.bmc.Region region = resolveRegion(regionCode, provider.getName());
    return DnsClient.builder().region(region).build(authProvider);
  }

  private static PlatformServiceException wrapLookupFailure(
      BmcException e, String resourceLabel, String resourceId) {
    if (e.getStatusCode() == NOT_FOUND) {
      return new PlatformServiceException(
          NOT_FOUND,
          OCIErrorFormatter.logAndShorten(resourceLabel + " not found: " + resourceId, e));
    }
    return new PlatformServiceException(
        BAD_REQUEST,
        OCIErrorFormatter.logAndShorten(
            resourceLabel + " details extraction failed for " + resourceId, e));
  }

  /**
   * Builds a VirtualNetworkClient authenticated with the provider credentials for the given region
   * code. Package-visible for tests.
   */
  VirtualNetworkClient getVirtualNetworkClient(Provider provider, String regionCode) {
    OCICloudInfo ociCloudInfo = requireOciCloudInfo(provider);
    AbstractAuthenticationDetailsProvider authProvider = buildAuthProvider(ociCloudInfo);
    com.oracle.bmc.Region region = resolveRegion(regionCode, provider.getName());
    return VirtualNetworkClient.builder().region(region).build(authProvider);
  }

  /**
   * Builds a ComputeClient authenticated with the provider credentials for the given region code.
   * Package-visible for tests.
   */
  ComputeClient getComputeClient(Provider provider, String regionCode) {
    OCICloudInfo ociCloudInfo = requireOciCloudInfo(provider);
    AbstractAuthenticationDetailsProvider authProvider = buildAuthProvider(ociCloudInfo);
    com.oracle.bmc.Region region = resolveRegion(regionCode, provider.getName());
    return ComputeClient.builder().region(region).build(authProvider);
  }

  // Performs a live OCI API round-trip to verify that the supplied API key credentials
  // authenticate and that the compartment OCID is reachable.
  private boolean validateApiKeyCredentials(Map<String, String> envVars, String providerName) {
    String compartmentId = envVars.get(OCI_COMPARTMENT_ID);
    String regionStr = envVars.get(OCI_REGION);

    com.oracle.bmc.Region region;
    try {
      region = resolveRegion(regionStr, providerName);
    } catch (PlatformServiceException e) {
      log.error(
          "Invalid OCI region '{}' for provider {}: {}", regionStr, providerName, e.getMessage());
      return false;
    }

    return validateIdentityAccess(
        buildApiKeyAuthProvider(envVars), region, compartmentId, providerName);
  }

  private boolean validateInstancePrincipalCredentials(
      Map<String, String> envVars, String providerName) {
    String compartmentId = envVars.get(OCI_COMPARTMENT_ID);
    String regionStr = envVars.get(OCI_REGION);

    com.oracle.bmc.Region region;
    try {
      region = resolveRegion(regionStr, providerName);
    } catch (PlatformServiceException e) {
      log.error(
          "Invalid OCI region '{}' for provider {}: {}", regionStr, providerName, e.getMessage());
      return false;
    }

    AbstractAuthenticationDetailsProvider authProvider =
        InstancePrincipalsAuthenticationDetailsProvider.builder().build();

    return validateIdentityAccess(authProvider, region, compartmentId, providerName);
  }

  private boolean validateIdentityAccess(
      AbstractAuthenticationDetailsProvider authProvider,
      com.oracle.bmc.Region region,
      String compartmentId,
      String providerName) {
    try (IdentityClient identityClient =
        IdentityClient.builder().region(region).build(authProvider)) {
      identityClient.listRegions(ListRegionsRequest.builder().build());

      identityClient.listAvailabilityDomains(
          ListAvailabilityDomainsRequest.builder().compartmentId(compartmentId).build());

      return true;
    } catch (BmcException e) {
      log.error(
          "OCI live credential validation failed for provider {} (HTTP {}, serviceCode={}): {}",
          providerName,
          e.getStatusCode(),
          e.getServiceCode(),
          e.getMessage());
      return false;
    } catch (Exception e) {
      log.error(
          "Unexpected error during OCI live credential validation for provider {}",
          providerName,
          e);
      return false;
    }
  }

  private AbstractAuthenticationDetailsProvider buildAuthProvider(OCICloudInfo ociCloudInfo) {
    if (ociCloudInfo.usesInstancePrincipal()) {
      return InstancePrincipalsAuthenticationDetailsProvider.builder().build();
    }
    return buildApiKeyAuthProvider(ociCloudInfo.getEnvVars());
  }

  private SimpleAuthenticationDetailsProvider buildApiKeyAuthProvider(Map<String, String> envVars) {
    String tenancyId = envVars.get(OCI_TENANCY_ID);
    String userId = envVars.get(OCI_USER_ID);
    String fingerprint = envVars.get(OCI_FINGERPRINT);
    String privateKeyContent = envVars.get(OCI_PRIVATE_KEY_CONTENT);
    return SimpleAuthenticationDetailsProvider.builder()
        .tenantId(tenancyId)
        .userId(userId)
        .fingerprint(fingerprint)
        .privateKeySupplier(
            () -> new ByteArrayInputStream(privateKeyContent.getBytes(StandardCharsets.UTF_8)))
        .build();
  }

  private OCICloudInfo requireOciCloudInfo(Provider provider) {
    if (provider.getDetails() == null
        || provider.getDetails().getCloudInfo() == null
        || provider.getDetails().getCloudInfo().getOci() == null) {
      throw new PlatformServiceException(BAD_REQUEST, "OCI cloud info not configured for provider");
    }
    return provider.getDetails().getCloudInfo().getOci();
  }

  private com.oracle.bmc.Region resolveRegion(String regionStr, String providerName) {
    try {
      return com.oracle.bmc.Region.fromRegionId(regionStr);
    } catch (IllegalArgumentException e) {
      throw new PlatformServiceException(
          BAD_REQUEST,
          String.format(
              "Invalid OCI region '%s' for provider %s: %s",
              regionStr, providerName, e.getMessage()));
    }
  }

  @Override
  public String createCapacityReservation(
      Provider provider,
      String reservationName,
      String regionCode,
      String availabilityZone,
      String instanceType,
      int count,
      Map<String, String> tags) {
    String compartmentId = requireOciCloudInfo(provider).getOciCompartmentId();
    InstanceReservationShapeConfigDetails shapeConfig = getFlexShapeConfig(provider, instanceType);
    String availabilityDomain =
        resolveAvailabilityDomain(provider, regionCode, compartmentId, availabilityZone);
    InstanceReservationConfigDetails config = reservationConfig(instanceType, count, shapeConfig);
    try (ComputeClient computeClient = getComputeClient(provider, regionCode)) {
      ComputeCapacityReservationSummary existing =
          selectExistingReservation(
              withDisplayName(
                  listCapacityReservations(
                      computeClient, compartmentId, availabilityDomain, reservationName),
                  reservationName));
      if (existing != null) {
        log.info(
            "Capacity reservation already exists: {} (ID: {}, state: {})",
            reservationName,
            existing.getId(),
            existing.getLifecycleState());
        return adoptCapacityReservation(
            computeClient, existing.getId(), instanceType, count, shapeConfig);
      }

      String reservationId =
          computeClient
              .createComputeCapacityReservation(
                  CreateComputeCapacityReservationRequest.builder()
                      .createComputeCapacityReservationDetails(
                          CreateComputeCapacityReservationDetails.builder()
                              .compartmentId(compartmentId)
                              .availabilityDomain(availabilityDomain)
                              .displayName(reservationName)
                              .isDefaultReservation(false)
                              .instanceReservationConfigs(List.of(config))
                              .freeformTags(tags == null ? Map.of() : tags)
                              .build())
                      .build())
              .getComputeCapacityReservation()
              .getId();
      try {
        // Active is set before the capacity configuration's reserved count is filled in.
        ComputeCapacityReservation reservation =
            waitUntilCapacityReservationActive(computeClient, reservationId, count);
        requireReservedCount(reservation, count);
      } catch (RuntimeException e) {
        // OCI reservations have no TTL; one the task never records is never released.
        try {
          deleteCapacityReservation(provider, regionCode, reservationId);
        } catch (RuntimeException deleteError) {
          log.error("Failed to delete capacity reservation {}", reservationId, deleteError);
          e.addSuppressed(deleteError);
        }
        throw e;
      }
      log.info(
          "Created capacity reservation {} (ID: {}) in {} for {} {} instances",
          reservationName,
          reservationId,
          availabilityDomain,
          count,
          instanceType);
      return reservationId;
    } catch (PlatformServiceException e) {
      throw e;
    } catch (BmcException e) {
      log.error("OCI capacity reservation creation failed: ", e);
      throw new PlatformServiceException(
          BAD_REQUEST, "Capacity reservation creation failed: " + e.getMessage());
    }
  }

  @Override
  public void deleteCapacityReservation(
      Provider provider, String regionCode, String capacityReservationId) {
    try (ComputeClient computeClient = getComputeClient(provider, regionCode)) {
      long deadline = capacityReservationDeadline();
      while (true) {
        if (isReservationGone(computeClient, capacityReservationId)) {
          log.info("Capacity reservation {} is already deleted", capacityReservationId);
          return;
        }
        detachInstancesFromReservation(computeClient, capacityReservationId, deadline);
        try {
          computeClient.deleteComputeCapacityReservation(
              DeleteComputeCapacityReservationRequest.builder()
                  .capacityReservationId(capacityReservationId)
                  .build());
        } catch (BmcException e) {
          if (e.getStatusCode() == NOT_FOUND) {
            log.info("Capacity reservation {} is already deleted", capacityReservationId);
            return;
          }
          // Instances can still be leaving the reservation when delete is attempted.
          if (e.getStatusCode() != CONFLICT || System.currentTimeMillis() >= deadline) {
            log.error("OCI capacity reservation deletion failed: ", e);
            throw new PlatformServiceException(
                BAD_REQUEST, "Capacity reservation deletion failed: " + e.getMessage());
          }
          sleepBetweenPolls();
          continue;
        }
        if (waitUntilReservationGone(computeClient, capacityReservationId, deadline)) {
          log.info(
              "Deleted capacity reservation {} in region {}", capacityReservationId, regionCode);
          return;
        }
        throw new PlatformServiceException(
            BAD_REQUEST,
            String.format(
                "Timed out waiting for capacity reservation %s to delete", capacityReservationId));
      }
    } catch (PlatformServiceException e) {
      throw e;
    } catch (BmcException e) {
      if (e.getStatusCode() == NOT_FOUND) {
        log.info("Capacity reservation {} is already deleted", capacityReservationId);
        return;
      }
      log.error("OCI capacity reservation deletion failed: ", e);
      throw new PlatformServiceException(
          BAD_REQUEST, "Capacity reservation deletion failed: " + e.getMessage());
    }
  }

  @Override
  public List<String> deleteUniverseCapacityReservations(
      Provider provider, String regionCode, UUID universeUUID) {
    String compartmentId = requireOciCloudInfo(provider).getOciCompartmentId();
    List<String> reservationIds;
    try (ComputeClient computeClient = getComputeClient(provider, regionCode)) {
      reservationIds =
          listCapacityReservations(computeClient, compartmentId, null, null).stream()
              .filter(
                  r ->
                      r.getFreeformTags() != null
                          && universeUUID
                              .toString()
                              .equals(r.getFreeformTags().get(UNIVERSE_UUID_TAG)))
              .map(ComputeCapacityReservationSummary::getId)
              .collect(Collectors.toList());
    } catch (BmcException e) {
      log.error("Listing OCI capacity reservations failed: ", e);
      throw new PlatformServiceException(
          BAD_REQUEST, "Listing capacity reservations failed: " + e.getMessage());
    }
    for (String reservationId : reservationIds) {
      log.info(
          "Deleting capacity reservation {} tagged with universe {}", reservationId, universeUUID);
      deleteCapacityReservation(provider, regionCode, reservationId);
    }
    return reservationIds;
  }

  @Override
  public Set<String> getCapacityReservationSupportedInstanceTypes(
      Provider provider, String regionCode, String availabilityZone) {
    String compartmentId = requireOciCloudInfo(provider).getOciCompartmentId();
    String availabilityDomain =
        resolveAvailabilityDomain(provider, regionCode, compartmentId, availabilityZone);
    Set<String> shapes = new HashSet<>();
    try (ComputeClient computeClient = getComputeClient(provider, regionCode)) {
      String page = null;
      do {
        ListComputeCapacityReservationInstanceShapesResponse response =
            computeClient.listComputeCapacityReservationInstanceShapes(
                ListComputeCapacityReservationInstanceShapesRequest.builder()
                    .compartmentId(compartmentId)
                    .availabilityDomain(availabilityDomain)
                    .page(page)
                    .build());
        if (response != null && response.getItems() != null) {
          response.getItems().forEach(s -> shapes.add(s.getInstanceShape()));
        }
        page = response == null ? null : response.getOpcNextPage();
      } while (StringUtils.isNotBlank(page));
    } catch (BmcException e) {
      log.error("Listing OCI capacity reservation shapes failed: ", e);
      throw new PlatformServiceException(
          BAD_REQUEST, "Listing capacity reservation shapes failed: " + e.getMessage());
    }
    return shapes;
  }

  @Nullable
  static InstanceReservationShapeConfigDetails getFlexShapeConfig(
      Provider provider, String instanceTypeCode) {
    if (!instanceTypeCode.contains("Flex")) {
      return null;
    }
    InstanceType instanceType = InstanceType.get(provider.getUuid(), instanceTypeCode);
    if (instanceType == null
        || instanceType.getNumCores() == null
        || instanceType.getMemSizeGB() == null) {
      throw new PlatformServiceException(
          BAD_REQUEST, "OCPUs and memory are required to reserve Flex shape " + instanceTypeCode);
    }
    // Must equal the shape config NodeManager passes at launch, or OCI will not place the
    // instance in the reservation. This SDK's reservation shape config has no NVMe field;
    // DenseIO and HPC Flex derive the drive count from the OCPU count.
    return InstanceReservationShapeConfigDetails.builder()
        .ocpus(instanceType.getNumCores().floatValue())
        .memoryInGBs(instanceType.getMemSizeGB().floatValue())
        .build();
  }

  String resolveAvailabilityDomain(
      Provider provider, String regionCode, String compartmentId, String zoneCode) {
    if (zoneCode.startsWith("ocid1.")) {
      return zoneCode;
    }
    List<String> names = listAvailabilityDomainNames(provider, regionCode, compartmentId);
    if (zoneCode.contains(":")) {
      for (String name : names) {
        if (name.equalsIgnoreCase(zoneCode)) {
          return name;
        }
      }
    }
    String target = zoneCode.toLowerCase();
    String suffix = null;
    if (target.startsWith("availability domain ")) {
      suffix = "-ad-" + target.substring("availability domain ".length()).trim();
    } else if (target.contains("-ad-")) {
      suffix = "-ad-" + target.substring(target.lastIndexOf("-ad-") + "-ad-".length());
    }
    if (suffix != null) {
      for (String name : names) {
        if (name.toLowerCase().endsWith(suffix)) {
          return name;
        }
      }
    }
    for (String name : names) {
      if (name.equalsIgnoreCase(zoneCode)) {
        return name;
      }
    }
    throw new PlatformServiceException(
        BAD_REQUEST,
        String.format(
            "Could not resolve OCI availability domain '%s'. Available: %s", zoneCode, names));
  }

  private List<String> listAvailabilityDomainNames(
      Provider provider, String regionCode, String compartmentId) {
    try (IdentityClient identityClient = getIdentityClient(provider, regionCode)) {
      return identityClient
          .listAvailabilityDomains(
              ListAvailabilityDomainsRequest.builder().compartmentId(compartmentId).build())
          .getItems()
          .stream()
          .map(AvailabilityDomain::getName)
          .collect(Collectors.toList());
    } catch (BmcException e) {
      throw new PlatformServiceException(
          BAD_REQUEST, "Availability domain lookup failed: " + e.getMessage());
    }
  }

  private static InstanceReservationConfigDetails reservationConfig(
      String instanceType, int count, InstanceReservationShapeConfigDetails shapeConfig) {
    InstanceReservationConfigDetails.Builder config =
        InstanceReservationConfigDetails.builder()
            .instanceShape(instanceType)
            .reservedCount((long) count);
    if (shapeConfig != null) {
      config.instanceShapeConfig(shapeConfig);
    }
    return config.build();
  }

  @Nullable
  private static ComputeCapacityReservationSummary selectExistingReservation(
      List<ComputeCapacityReservationSummary> existing) {
    ComputeCapacityReservationSummary pending = null;
    for (ComputeCapacityReservationSummary summary : existing) {
      ComputeCapacityReservation.LifecycleState state = summary.getLifecycleState();
      if (state == ComputeCapacityReservation.LifecycleState.Active) {
        return summary;
      }
      if ((state == ComputeCapacityReservation.LifecycleState.Creating
              || state == ComputeCapacityReservation.LifecycleState.Updating)
          && pending == null) {
        pending = summary;
      }
    }
    return pending;
  }

  // The name is unique to the universe, zone and instance type, and a retry cannot change the
  // count or shape, so a mismatch means the reservation was not left behind by this task.
  private String adoptCapacityReservation(
      ComputeClient computeClient,
      String reservationId,
      String instanceType,
      int count,
      InstanceReservationShapeConfigDetails shapeConfig) {
    ComputeCapacityReservation reservation =
        waitUntilCapacityReservationActive(computeClient, reservationId, count);
    if (!reservationMatches(reservation, instanceType, count, shapeConfig)) {
      List<InstanceReservationConfig> configs = reservation.getInstanceReservationConfigs();
      throw new PlatformServiceException(
          BAD_REQUEST,
          String.format(
              "Capacity reservation %s already exists with a different configuration: reserved %d"
                  + " %s, expected %d %s",
              reservationId,
              reservedCount(reservation),
              configs == null
                  ? null
                  : configs.stream()
                      .map(InstanceReservationConfig::getInstanceShape)
                      .collect(Collectors.joining(",")),
              count,
              instanceType));
    }
    return reservationId;
  }

  private static boolean reservationMatches(
      ComputeCapacityReservation reservation,
      String instanceType,
      int count,
      InstanceReservationShapeConfigDetails shapeConfig) {
    List<InstanceReservationConfig> configs = reservation.getInstanceReservationConfigs();
    if (configs == null || configs.size() != 1) {
      return false;
    }
    InstanceReservationConfig config = configs.get(0);
    return instanceType.equals(config.getInstanceShape())
        && reservedCount(reservation) == count
        && shapeConfigMatches(config.getInstanceShapeConfig(), shapeConfig);
  }

  private static boolean shapeConfigMatches(
      InstanceReservationShapeConfigDetails actual,
      InstanceReservationShapeConfigDetails expected) {
    if (expected == null) {
      return actual == null || (actual.getOcpus() == null && actual.getMemoryInGBs() == null);
    }
    if (actual == null) {
      return false;
    }
    return floatsEqual(actual.getOcpus(), expected.getOcpus())
        && floatsEqual(actual.getMemoryInGBs(), expected.getMemoryInGBs());
  }

  private static boolean floatsEqual(Float left, Float right) {
    if (left == null || right == null) {
      return left == null && right == null;
    }
    return Float.compare(left, right) == 0;
  }

  private static void requireReservedCount(ComputeCapacityReservation reservation, int count) {
    long reserved = reservedCount(reservation);
    if (reserved < count) {
      throw new PlatformServiceException(
          BAD_REQUEST,
          String.format(
              "Capacity reservation %s reserved %d of %d instances",
              reservation.getId(), reserved, count));
    }
  }

  // The console's "Reserved capacity" is the per-config count. The top-level field is that sum
  // and stays 0 until the create work request finishes.
  static long reservedCount(ComputeCapacityReservation reservation) {
    long fromConfigs = 0;
    boolean sawConfig = false;
    if (reservation.getInstanceReservationConfigs() != null) {
      for (InstanceReservationConfig config : reservation.getInstanceReservationConfigs()) {
        if (config.getReservedCount() != null) {
          sawConfig = true;
          fromConfigs += config.getReservedCount();
        }
      }
    }
    long topLevel =
        reservation.getReservedInstanceCount() == null ? 0 : reservation.getReservedInstanceCount();
    return sawConfig ? Math.max(fromConfigs, topLevel) : topLevel;
  }

  private List<ComputeCapacityReservationSummary> listCapacityReservations(
      ComputeClient computeClient,
      String compartmentId,
      @Nullable String availabilityDomain,
      @Nullable String displayName) {
    List<ComputeCapacityReservationSummary> all = new ArrayList<>();
    String page = null;
    do {
      ListComputeCapacityReservationsResponse response =
          computeClient.listComputeCapacityReservations(
              ListComputeCapacityReservationsRequest.builder()
                  .compartmentId(compartmentId)
                  .availabilityDomain(availabilityDomain)
                  .displayName(displayName)
                  .page(page)
                  .build());
      if (response != null && response.getItems() != null) {
        all.addAll(response.getItems());
      }
      page = response == null ? null : response.getOpcNextPage();
    } while (StringUtils.isNotBlank(page));
    return all.stream()
        .filter(
            r ->
                r.getLifecycleState() != ComputeCapacityReservation.LifecycleState.Deleted
                    && r.getLifecycleState() != ComputeCapacityReservation.LifecycleState.Deleting)
        .collect(Collectors.toList());
  }

  // The display name filter of the list call can return differently named reservations.
  private static List<ComputeCapacityReservationSummary> withDisplayName(
      List<ComputeCapacityReservationSummary> reservations, String displayName) {
    return reservations.stream()
        .filter(
            r -> {
              if (!displayName.equals(r.getDisplayName())) {
                log.info(
                    "Ignoring capacity reservation {} named {}; expected {}",
                    r.getId(),
                    r.getDisplayName(),
                    displayName);
                return false;
              }
              return true;
            })
        .collect(Collectors.toList());
  }

  private ComputeCapacityReservation waitUntilCapacityReservationActive(
      ComputeClient computeClient, String reservationId) {
    return waitUntilCapacityReservationActive(computeClient, reservationId, 0);
  }

  private ComputeCapacityReservation waitUntilCapacityReservationActive(
      ComputeClient computeClient, String reservationId, int count) {
    long deadline = capacityReservationDeadline();
    while (true) {
      ComputeCapacityReservation reservation = getCapacityReservation(computeClient, reservationId);
      if (reservation == null) {
        throw new PlatformServiceException(
            BAD_REQUEST, "Capacity reservation " + reservationId + " was not found");
      }
      ComputeCapacityReservation.LifecycleState state = reservation.getLifecycleState();
      if (state == ComputeCapacityReservation.LifecycleState.Active
          && (count <= 0 || reservedCount(reservation) > 0)) {
        return reservation;
      }
      if (state == ComputeCapacityReservation.LifecycleState.Deleted
          || state == ComputeCapacityReservation.LifecycleState.Deleting) {
        throw new PlatformServiceException(
            BAD_REQUEST,
            String.format(
                "Capacity reservation %s entered %s before becoming active", reservationId, state));
      }
      if (System.currentTimeMillis() >= deadline) {
        throw new PlatformServiceException(
            BAD_REQUEST,
            String.format(
                "Timed out waiting for capacity reservation %s; last state %s, reserved %d of %d",
                reservationId, state, reservedCount(reservation), count));
      }
      sleepBetweenPolls();
    }
  }

  @Nullable
  private ComputeCapacityReservation getCapacityReservation(
      ComputeClient computeClient, String reservationId) {
    try {
      GetComputeCapacityReservationResponse response =
          computeClient.getComputeCapacityReservation(
              GetComputeCapacityReservationRequest.builder()
                  .capacityReservationId(reservationId)
                  .build());
      if (response == null || response.getComputeCapacityReservation() == null) {
        throw new PlatformServiceException(
            BAD_REQUEST, "Capacity reservation " + reservationId + " was not found");
      }
      return response.getComputeCapacityReservation();
    } catch (BmcException e) {
      if (e.getStatusCode() == NOT_FOUND) {
        return null;
      }
      throw e;
    }
  }

  private boolean isReservationGone(ComputeClient computeClient, String reservationId) {
    ComputeCapacityReservation reservation = getCapacityReservation(computeClient, reservationId);
    return reservation == null
        || reservation.getLifecycleState() == ComputeCapacityReservation.LifecycleState.Deleted;
  }

  private boolean waitUntilReservationGone(
      ComputeClient computeClient, String reservationId, long deadline) {
    while (true) {
      if (isReservationGone(computeClient, reservationId)) {
        return true;
      }
      if (System.currentTimeMillis() >= deadline) {
        return false;
      }
      sleepBetweenPolls();
    }
  }

  private void detachInstancesFromReservation(
      ComputeClient computeClient, String reservationId, long deadline) {
    while (true) {
      List<CapacityReservationInstanceSummary> instances =
          listReservationInstances(computeClient, reservationId);
      if (instances.isEmpty()) {
        return;
      }
      for (CapacityReservationInstanceSummary instance : instances) {
        try {
          log.info(
              "Removing instance {} from capacity reservation {}", instance.getId(), reservationId);
          computeClient.updateInstance(
              UpdateInstanceRequest.builder()
                  .instanceId(instance.getId())
                  .updateInstanceDetails(
                      UpdateInstanceDetails.builder().capacityReservationId("").build())
                  .build());
        } catch (BmcException e) {
          if (e.getStatusCode() == NOT_FOUND || e.getStatusCode() == CONFLICT) {
            continue;
          }
          throw e;
        }
      }
      if (System.currentTimeMillis() >= deadline) {
        throw new PlatformServiceException(
            BAD_REQUEST,
            String.format(
                "Timed out removing instances from capacity reservation %s", reservationId));
      }
      sleepBetweenPolls();
    }
  }

  private List<CapacityReservationInstanceSummary> listReservationInstances(
      ComputeClient computeClient, String reservationId) {
    List<CapacityReservationInstanceSummary> all = new ArrayList<>();
    String page = null;
    do {
      ListComputeCapacityReservationInstancesResponse response;
      try {
        response =
            computeClient.listComputeCapacityReservationInstances(
                ListComputeCapacityReservationInstancesRequest.builder()
                    .capacityReservationId(reservationId)
                    .page(page)
                    .build());
      } catch (BmcException e) {
        if (e.getStatusCode() == NOT_FOUND) {
          return List.of();
        }
        throw e;
      }
      if (response != null && response.getItems() != null) {
        all.addAll(response.getItems());
      }
      page = response == null ? null : response.getOpcNextPage();
    } while (StringUtils.isNotBlank(page));
    return all;
  }

  private long capacityReservationDeadline() {
    return System.currentTimeMillis()
        + runtimeConfGetter.getGlobalConf(GlobalConfKeys.ociCapacityReservationTimeout).toMillis();
  }

  /** Package-visible for tests. */
  void sleepBetweenPolls() {
    try {
      Thread.sleep(
          runtimeConfGetter
              .getGlobalConf(GlobalConfKeys.ociCapacityReservationPollInterval)
              .toMillis());
    } catch (InterruptedException e) {
      Thread.currentThread().interrupt();
      throw new RuntimeException("Interrupted waiting for OCI capacity reservation", e);
    }
  }

  /** Builds an IdentityClient for the given region code. Package-visible for tests. */
  IdentityClient getIdentityClient(Provider provider, String regionCode) {
    OCICloudInfo ociCloudInfo = requireOciCloudInfo(provider);
    AbstractAuthenticationDetailsProvider authProvider = buildAuthProvider(ociCloudInfo);
    com.oracle.bmc.Region region = resolveRegion(regionCode, provider.getName());
    return IdentityClient.builder().region(region).build(authProvider);
  }

  @Override
  public boolean isValidCredsKms(ObjectNode config, UUID customerUUID) {
    return true;
  }

  @Override
  public void manageNodeGroup(
      Provider provider,
      String regionCode,
      String lbName,
      Map<AvailabilityZone, Set<NodeID>> azToNodeIDs,
      List<Integer> ports,
      NLBHealthCheckConfiguration healthCheckConfig) {
    throw new UnsupportedOperationException("OCI load balancer management is not yet supported");
  }
}
