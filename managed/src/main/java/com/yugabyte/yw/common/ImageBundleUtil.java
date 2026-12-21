package com.yugabyte.yw.common;

import static play.mvc.Http.Status.BAD_REQUEST;
import static play.mvc.Http.Status.INTERNAL_SERVER_ERROR;
import static play.mvc.Http.Status.NOT_FOUND;

import com.google.inject.Inject;
import com.oracle.bmc.core.model.Image;
import com.yugabyte.yw.cloud.PublicCloudConstants.Architecture;
import com.yugabyte.yw.cloud.oci.OCICloudImpl;
import com.yugabyte.yw.cloud.oci.OCICloudUtil;
import com.yugabyte.yw.commissioner.Common;
import com.yugabyte.yw.commissioner.Common.CloudType;
import com.yugabyte.yw.commissioner.tasks.subtasks.cloud.CloudImageBundleSetup;
import com.yugabyte.yw.common.config.GlobalConfKeys;
import com.yugabyte.yw.common.config.RuntimeConfGetter;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams.Cluster;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams.UserIntent;
import com.yugabyte.yw.models.Customer;
import com.yugabyte.yw.models.ImageBundle;
import com.yugabyte.yw.models.ImageBundle.ImageBundleType;
import com.yugabyte.yw.models.ImageBundleDetails;
import com.yugabyte.yw.models.ImageBundleDetails.BundleInfo;
import com.yugabyte.yw.models.Provider;
import com.yugabyte.yw.models.ProviderDetails;
import com.yugabyte.yw.models.Region;
import com.yugabyte.yw.models.Universe;
import com.yugabyte.yw.models.helpers.NodeDetails;
import com.yugabyte.yw.models.helpers.provider.region.AzureRegionCloudInfo;
import com.yugabyte.yw.models.helpers.provider.region.GCPRegionCloudInfo;
import java.util.HashMap;
import java.util.List;
import java.util.Map;
import java.util.Set;
import java.util.UUID;
import java.util.stream.Collectors;
import javax.annotation.Nullable;
import lombok.extern.slf4j.Slf4j;
import org.apache.commons.lang3.StringUtils;

@Slf4j
public class ImageBundleUtil {

  @Inject private CloudQueryHelper cloudQueryHelper;
  @Inject private RuntimeConfGetter runtimeConfGetter;
  @Inject private OCICloudImpl ociCloudImpl;

  /**
   * Sets isImageMarketplaceBased on every region of an OCI bundle from OCI's record of the image
   * and its base images, so a value sent by the client is never kept. A region whose image matches
   * storedDetails keeps the stored flag, which avoids lookups on every save. Bundles of other
   * clouds never carry the flag. Callers that change a region's image in place must clear its flag
   * first.
   */
  public void setImageMarketplaceBasedFlags(
      Provider provider, ImageBundleDetails details, @Nullable ImageBundleDetails storedDetails) {
    if (details == null || details.getRegions() == null) {
      return;
    }
    Map<String, BundleInfo> storedRegions =
        storedDetails == null ? null : storedDetails.getRegions();
    details
        .getRegions()
        .forEach(
            (regionCode, info) -> {
              if (info == null) {
                return;
              }
              if (provider.getCloudCode() != CloudType.oci
                  || StringUtils.isBlank(info.getYbImage())) {
                info.setIsImageMarketplaceBased(null);
                return;
              }
              BundleInfo stored = storedRegions == null ? null : storedRegions.get(regionCode);
              if (stored != null
                  && info.getYbImage().equals(stored.getYbImage())
                  && stored.getIsImageMarketplaceBased() != null) {
                info.setIsImageMarketplaceBased(stored.getIsImageMarketplaceBased());
                return;
              }
              info.setIsImageMarketplaceBased(
                  lookUpImageMarketplaceBased(provider, regionCode, info.getYbImage()));
            });
  }

  /**
   * Asks OCI whether an image is a Marketplace image or a custom image built from one. Returns null
   * when a base image can no longer be read, so the origin is unknown. Throws when the image itself
   * cannot be looked up.
   */
  @Nullable
  public Boolean lookUpImageMarketplaceBased(Provider provider, String regionCode, String imageId) {
    Image image = ociCloudImpl.getImageOrBadRequest(provider, regionCode, imageId);
    return isMarketplaceBased(provider, regionCode, image);
  }

  @Nullable
  private Boolean isMarketplaceBased(Provider provider, String regionCode, Image image) {
    switch (OCICloudUtil.getImageType(image)) {
      case MARKETPLACE:
        return true;
      case PLATFORM:
        return false;
      default:
        try {
          return ociCloudImpl.getMarketplaceBaseImageId(provider, regionCode, image) != null;
        } catch (PlatformServiceException e) {
          if (e.getHttpStatus() != NOT_FOUND) {
            throw e;
          }
          log.warn(
              "Cannot tell whether OCI image {} in region {} was built from a Marketplace image,"
                  + " leaving isImageMarketplaceBased unset: {}",
              image.getId(),
              regionCode,
              e.getMessage());
          return null;
        }
    }
  }

  /** Same as above, comparing against what is currently stored for the bundle. */
  public void setImageMarketplaceBasedFlags(Provider provider, ImageBundle bundle) {
    ImageBundle stored = bundle.getUuid() == null ? null : ImageBundle.get(bundle.getUuid());
    setImageMarketplaceBasedFlags(
        provider, bundle.getDetails(), stored == null ? null : stored.getDetails());
  }

  /**
   * Looks up isImageMarketplaceBased for a region of a stored OCI bundle and stores it if the
   * region still has that image and no flag. Unlike a bundle save, never throws: returns null when
   * the origin can't be determined, and the looked-up value even if storing it fails.
   */
  @Nullable
  public Boolean lookUpAndStoreImageMarketplaceBased(
      ImageBundle bundle, String regionCode, String imageId) {
    Boolean marketplaceBased;
    try {
      marketplaceBased = lookUpImageMarketplaceBased(bundle.getProvider(), regionCode, imageId);
    } catch (RuntimeException e) {
      log.warn(
          "Could not look up whether OCI image {} in region {} is Marketplace-based",
          imageId,
          regionCode,
          e);
      return null;
    }
    if (marketplaceBased == null) {
      return null;
    }
    try {
      // Re-read so that a bundle edit made since the first read is not overwritten.
      ImageBundle latest = ImageBundle.get(bundle.getUuid());
      BundleInfo info =
          latest == null || latest.getDetails() == null || latest.getDetails().getRegions() == null
              ? null
              : latest.getDetails().getRegions().get(regionCode);
      if (info != null
          && imageId.equals(info.getYbImage())
          && info.getIsImageMarketplaceBased() == null) {
        info.setIsImageMarketplaceBased(marketplaceBased);
        latest.setDetails(latest.getDetails());
        latest.update();
      }
    } catch (RuntimeException e) {
      log.warn(
          "Could not store isImageMarketplaceBased for region {} of image bundle {}",
          regionCode,
          bundle.getUuid(),
          e);
    }
    return marketplaceBased;
  }

  /**
   * Fills the unknown isImageMarketplaceBased flags of a provider's OCI bundles, such as those of
   * bundles created before the flag existed. A provider save leaves unchanged bundles alone, so
   * without this they stay unknown until an upgrade precheck looks them up. Best effort: a failed
   * lookup is logged and the flag stays unknown.
   */
  public void fillMissingImageMarketplaceBasedFlags(Provider provider) {
    if (provider.getCloudCode() != CloudType.oci) {
      return;
    }
    for (ImageBundle bundle : ImageBundle.getAll(provider.getUuid())) {
      if (bundle.getDetails() == null || bundle.getDetails().getRegions() == null) {
        continue;
      }
      bundle
          .getDetails()
          .getRegions()
          .forEach(
              (regionCode, info) -> {
                if (info != null
                    && StringUtils.isNotBlank(info.getYbImage())
                    && info.getIsImageMarketplaceBased() == null) {
                  lookUpAndStoreImageMarketplaceBased(bundle, regionCode, info.getYbImage());
                }
              });
    }
  }

  public ImageBundle.NodeProperties getNodePropertiesOrFail(
      UUID imageBundleUUID, String region, String cloudCode) {
    // Disable the imageBundle validation check, till the time we have image bundle
    // as first class property in provider, so that we can fallback to region.
    boolean imageBundleValidationDisabled =
        runtimeConfGetter.getStaticConf().getBoolean("yb.cloud.enabled")
            || runtimeConfGetter.getGlobalConf(GlobalConfKeys.disableImageBundleValidation);
    ImageBundle.NodeProperties properties = new ImageBundle.NodeProperties();
    ImageBundle bundle = ImageBundle.getOrBadRequest(imageBundleUUID);
    ProviderDetails providerDetails = bundle.getProvider().getDetails();
    ImageBundleDetails bundleDetails = bundle.getDetails();
    if (Common.CloudType.valueOf(cloudCode).usesPerRegionImages()) {
      Map<String, ImageBundleDetails.BundleInfo> regionsBundleInfo =
          bundle.getDetails().getRegions();

      if (regionsBundleInfo.containsKey(region) || imageBundleValidationDisabled) {
        ImageBundleDetails.BundleInfo bundleInfo = new ImageBundleDetails.BundleInfo();
        if (regionsBundleInfo.containsKey(region)) {
          bundleInfo = regionsBundleInfo.get(region);
          properties.setMachineImage(bundleInfo.getYbImage());
          properties.setSshPort(bundleDetails.getSshPort());
          properties.setSshUser(bundleDetails.getSshUser());
        } else if (imageBundleValidationDisabled) {
          // In case the region object is not present in the imageBundle, & we have
          // disabled imageBundleValidation, add the empty BundleInfo object for that region.
          // So as when the imageBundle becomes first level property, we will have the complete
          // imageBundle info object.
          regionsBundleInfo.put(region, bundleInfo);
          bundle.getDetails().setRegions(regionsBundleInfo);
          bundle.update();
        }
        if (properties.getMachineImage() == null) {
          if (bundle.getMetadata().getType() != ImageBundleType.CUSTOM) {
            Region r = Region.getByCode(bundle.getProvider(), region);
            // In case the per-region image is not present in the bundle - we will extract
            // the image from YBA's metadata for YBA managed bundles else we will fail.
            if (properties.getMachineImage() == null) {
              // In case it is still null, we will try to fetch from the regionMetadata.
              Architecture arch = r.getArchitecture();
              if (arch == null) {
                arch = Architecture.x86_64;
              }
              properties.setMachineImage(cloudQueryHelper.getDefaultImage(r, arch.toString()));
            }
          } else {
            throw new PlatformServiceException(
                INTERNAL_SERVER_ERROR,
                String.format(
                    "Image information is missing from bundle %s for region %s",
                    bundle.getName(), region));
          }
        }
        if (properties.getSshPort() == null) {
          properties.setSshPort(providerDetails.getSshPort());
        }
        if (properties.getSshUser() == null) {
          properties.setSshUser(providerDetails.getSshUser());
        }
      } else if (!regionsBundleInfo.containsKey(region)) {
        throw new PlatformServiceException(
            INTERNAL_SERVER_ERROR, "Region information is missing from the image bundle.");
      }
    } else {
      properties.setMachineImage(bundle.getDetails().getGlobalYbImage());
      String sshUser = bundleDetails.getSshUser();
      if (StringUtils.isBlank(sshUser)) {
        sshUser = providerDetails.getSshUser();
      }
      Integer sshPort = bundleDetails.getSshPort();
      if (sshPort == null) {
        sshPort = providerDetails.getSshPort();
      }
      properties.setSshUser(sshUser);
      properties.setSshPort(sshPort);
    }

    return properties;
  }

  public void updateImageBundleIfRequired(
      Provider provider, List<Region> regions, ImageBundle bundle) {
    Map<String, Region> regionsImageMap =
        regions.stream().collect(Collectors.toMap(r -> r.getCode(), r -> r));
    if (runtimeConfGetter.getGlobalConf(GlobalConfKeys.disableImageBundleValidation)) {
      // in case this is disabled, that means we still allow imageAMI edit on the region
      // level itself. Need to ensure, that region AMI ID is in sync with imageBundle.
      if (provider.getCloudCode().usesPerRegionImages()) {
        Map<String, ImageBundleDetails.BundleInfo> bundleInfo = bundle.getDetails().getRegions();
        regionsImageMap.forEach(
            (code, region) -> {
              String ybImage = region.getYbImage();
              ImageBundleDetails.BundleInfo info = bundleInfo.get(code);
              if (info == null) {
                info = new ImageBundleDetails.BundleInfo();
                bundleInfo.put(code, info);
              }
              if (ybImage != null && !ybImage.equals(info.getYbImage())) {
                info.setYbImage(ybImage);
                info.setIsImageMarketplaceBased(null);
              }
            });
        if (!regionsImageMap.isEmpty()) {
          bundle.getDetails().setRegions(bundleInfo);
          setImageMarketplaceBasedFlags(provider, bundle);
          bundle.update();
        }
      } else {
        String ybImage = null;
        if (provider.getCloudCode().equals(CloudType.gcp)) {
          GCPRegionCloudInfo gcpRegionCloudInfo =
              regions.get(0).getDetails().getCloudInfo().getGcp();
          ybImage = gcpRegionCloudInfo.getYbImage();
        } else if (provider.getCloudCode().equals(CloudType.azu)) {
          AzureRegionCloudInfo azuRegionCloudInfo =
              regions.get(0).getDetails().getCloudInfo().getAzu();
          ybImage = azuRegionCloudInfo.getYbImage();
        }

        if (ybImage != null) {
          bundle.getDetails().setGlobalYbImage(ybImage);
          bundle.update();
        }
      }
    }
  }

  /*
   * Returns the default image bundle associated with the universe. In case, the universe
   * has `arch` specified as top level property we will filter the default based on the
   * achitecture, else we will return the first one from the list of default bundles.
   */
  public static ImageBundle getDefaultBundleForUniverse(
      Architecture arch, List<ImageBundle> defaultBundles) {
    ImageBundle defaultBundle;
    if (arch == null) {
      defaultBundle = defaultBundles.get(0);
    } else {
      defaultBundle =
          defaultBundles.stream()
              .filter(bundle -> bundle.getDetails().getArch().equals(arch))
              .findFirst()
              .orElse(null);
    }

    return defaultBundle;
  }

  /**
   * Refuses a bundle whose architecture differs from the universe's, as its images cannot boot on
   * the universe's instance types. A universe whose architecture is unknown is not checked.
   */
  public static void checkArchMatchesUniverse(Universe universe, ImageBundle bundle) {
    Architecture universeArch = universe.getUniverseDetails().arch;
    Architecture bundleArch = bundle.getDetails().getArch();
    if (universeArch != null && bundleArch != universeArch) {
      throw new PlatformServiceException(
          BAD_REQUEST,
          String.format(
              "Image bundle %s is for %s, but universe %s runs on %s.",
              bundle.getName(), bundleArch, universe.getName(), universeArch));
    }
  }

  public void migrateImageBundlesForProviders(Provider provider) {
    boolean enableVMOSPatching = runtimeConfGetter.getGlobalConf(GlobalConfKeys.enableVMOSPatching);
    List<ImageBundle> bundles = provider.getImageBundles();
    if (bundles.size() == 0) {
      return;
    }
    long customBundlesCount =
        bundles.stream()
            .filter(
                iB ->
                    iB.getMetadata() != null
                        && iB.getMetadata().getType() != null
                        && iB.getMetadata().getType() == ImageBundleType.CUSTOM)
            .count();
    if (customBundlesCount == bundles.size()) {
      // We will not generate image bundles in case a provider contains
      // all explicit marked custom bundles.
      return;
    }

    // Retrive the currentYbaDefaultImageBundles, so that we can mark them YBA_DEPRECATED.
    boolean x86YBADefaultBundleMarkedDefault = false;
    boolean aarch64YBADefaultBundleMarkedDefault = false;
    List<ImageBundle> getYbaDefaultImageBundles =
        ImageBundle.getYBADefaultBundles(provider.getUuid());
    if (getYbaDefaultImageBundles.size() == 0) {
      // These will be the bundles created before migration & does not contain the metadata.
      List<ImageBundle> providerBundles = provider.getImageBundles();
      x86YBADefaultBundleMarkedDefault =
          provider.getImageBundles().stream()
              .noneMatch(
                  bundle ->
                      bundle.getDetails().getArch() == Architecture.x86_64
                          && bundle.getUseAsDefault());

      aarch64YBADefaultBundleMarkedDefault =
          provider.getImageBundles().stream()
              .noneMatch(
                  bundle ->
                      bundle.getDetails().getArch() == Architecture.aarch64
                          && bundle.getUseAsDefault());
    } else {
      for (ImageBundle ybaDefaultBundle : getYbaDefaultImageBundles) {
        if (ybaDefaultBundle.getDetails() == null) {
          continue;
        }
        boolean isMarkedDefault = ybaDefaultBundle.getUseAsDefault().booleanValue();
        Architecture bundleArch = ybaDefaultBundle.getDetails().getArch();
        if (bundleArch == Architecture.aarch64 && isMarkedDefault) {
          aarch64YBADefaultBundleMarkedDefault = true;
        }
        if (bundleArch == Architecture.x86_64 && isMarkedDefault) {
          x86YBADefaultBundleMarkedDefault = true;
        }

        if (ybaDefaultBundle.getMetadata() != null
            && ybaDefaultBundle.getMetadata().getType() != null) {
          ybaDefaultBundle.getMetadata().setType(ImageBundleType.YBA_DEPRECATED);
          if (isMarkedDefault) {
            ybaDefaultBundle.setUseAsDefault(false);
          }
          ybaDefaultBundle.update();
        }
      }
    }

    // Populate the new YBA_ACTIVE bundle for x86 arch.
    CloudImageBundleSetup.generateYBADefaultImageBundle(
        provider,
        cloudQueryHelper,
        this,
        Architecture.x86_64,
        x86YBADefaultBundleMarkedDefault,
        true,
        enableVMOSPatching);
    // Populate the new YBA_ACTIVE bundle for aarch64 arch.
    CloudImageBundleSetup.generateYBADefaultImageBundle(
        provider,
        cloudQueryHelper,
        this,
        Architecture.aarch64,
        aarch64YBADefaultBundleMarkedDefault,
        true,
        enableVMOSPatching);
  }

  public boolean shouldMigrateYBADefaultBundles(
      Map<String, String> currOSVersionDBMap, Provider provider) {
    String providerCode = provider.getCode();
    if (currOSVersionDBMap != null
        && currOSVersionDBMap.containsKey("version")
        && !currOSVersionDBMap
            .get("version")
            .equals(CloudImageBundleSetup.CLOUD_OS_MAP.get(providerCode).getVersion())) {
      return true;
    }

    List<ImageBundle> getYbaDefaultImageBundles =
        ImageBundle.getYBADefaultBundles(provider.getUuid());
    if (getYbaDefaultImageBundles.size() != 0) {
      ImageBundle ybaDefaultBundle = getYbaDefaultImageBundles.get(0);
      if (ybaDefaultBundle.getMetadata() == null
          || (ybaDefaultBundle.getMetadata() != null
              && ybaDefaultBundle.getMetadata().getVersion() != null
              && !(ybaDefaultBundle.getMetadata().getVersion())
                  .equals(CloudImageBundleSetup.CLOUD_OS_MAP.get(providerCode).getVersion()))) {
        return true;
      }
    } else if (getYbaDefaultImageBundles.size() == 0) {
      return true;
    }

    return false;
  }

  public Map<UUID, ImageBundle> collectUniversesImageBundles() {
    Map<UUID, ImageBundle> imageBundleMap = new HashMap<>();
    for (Customer customer : Customer.getAll()) {
      Set<Universe> universes = Universe.getAllWithoutResources(customer);

      for (Universe universe : universes) {
        for (Cluster cluster : universe.getUniverseDetails().clusters) {
          UserIntent userIntent = cluster.userIntent;

          for (UUID imageBundleUUID : userIntent.getAllImageBundles()) {
            if (imageBundleUUID != null && !imageBundleMap.containsKey(imageBundleUUID)) {
              ImageBundle bundle = ImageBundle.get(imageBundleUUID);
              imageBundleMap.put(imageBundleUUID, bundle);
            }
          }
        }
      }
    }

    return imageBundleMap;
  }

  /** Find and return the SSH user that works for the node. */
  public String findEffectiveSshUser(
      Provider provider, Universe universe, UserIntent userIntent, NodeDetails nodeDetails) {
    ProviderDetails providerDetails = provider.getDetails();
    String sshUser = providerDetails.getSshUser();
    if (StringUtils.isBlank(sshUser)) {
      CloudType cloudType = universe.getNodeDeploymentMode(nodeDetails);
      sshUser = cloudType.getSshUser();
    }
    UUID imageBundleUUID =
        Util.retreiveImageBundleUUID(universe.getUniverseDetails().arch, userIntent, provider);
    if (imageBundleUUID != null) {
      ImageBundle.NodeProperties toOverwriteNodeProperties =
          getNodePropertiesOrFail(
              imageBundleUUID, nodeDetails.cloudInfo.region, provider.getCloudCode().toString());
      sshUser = toOverwriteNodeProperties.getSshUser();
    }
    return sshUser;
  }
}
