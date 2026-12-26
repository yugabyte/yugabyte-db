// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.common;

import static play.mvc.Http.Status.BAD_REQUEST;
import static play.mvc.Http.Status.EXPECTATION_FAILED;
import static play.mvc.Http.Status.INTERNAL_SERVER_ERROR;
import static play.mvc.Http.Status.PRECONDITION_FAILED;

import com.fasterxml.jackson.databind.JsonNode;
import com.google.api.gax.paging.Page;
import com.google.api.gax.retrying.RetrySettings;
import com.google.auth.Credentials;
import com.google.auth.oauth2.GoogleCredentials;
import com.google.cloud.BatchResult;
import com.google.cloud.logging.LogEntry;
import com.google.cloud.logging.Logging;
import com.google.cloud.logging.Logging.EntryListOption;
import com.google.cloud.logging.LoggingOptions;
import com.google.cloud.storage.Blob;
import com.google.cloud.storage.BlobId;
import com.google.cloud.storage.BlobInfo;
import com.google.cloud.storage.Bucket;
import com.google.cloud.storage.Storage;
import com.google.cloud.storage.Storage.BlobListOption;
import com.google.cloud.storage.Storage.BucketListOption;
import com.google.cloud.storage.StorageBatch;
import com.google.cloud.storage.StorageException;
import com.google.cloud.storage.StorageOptions;
import com.google.inject.Inject;
import com.google.inject.Singleton;
import com.yugabyte.yw.common.UniverseInterruptionResult.InterruptionStatus;
import com.yugabyte.yw.common.backuprestore.BackupUtil;
import com.yugabyte.yw.common.backuprestore.ybc.YbcBackupUtil;
import com.yugabyte.yw.common.backuprestore.ybc.YbcBackupUtil.YbcBackupResponse;
import com.yugabyte.yw.common.backuprestore.ybc.YbcBackupUtil.YbcBackupResponse.ResponseCloudStoreSpec;
import com.yugabyte.yw.common.config.GlobalConfKeys;
import com.yugabyte.yw.common.config.RuntimeConfGetter;
import com.yugabyte.yw.models.Provider;
import com.yugabyte.yw.models.Universe;
import com.yugabyte.yw.models.configs.CustomerConfig;
import com.yugabyte.yw.models.configs.data.CustomerConfigData;
import com.yugabyte.yw.models.configs.data.CustomerConfigStorageGCSData;
import com.yugabyte.yw.models.configs.data.CustomerConfigStorageGCSData.RegionLocations;
import com.yugabyte.yw.models.helpers.CloudInfoInterface.VPCType;
import com.yugabyte.yw.models.helpers.NodeDetails;
import com.yugabyte.yw.models.helpers.provider.GCPCloudInfo;
import java.io.BufferedReader;
import java.io.ByteArrayInputStream;
import java.io.File;
import java.io.FileInputStream;
import java.io.IOException;
import java.io.InputStream;
import java.io.InputStreamReader;
import java.net.HttpURLConnection;
import java.net.URL;
import java.nio.channels.Channels;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.nio.file.Path;
import java.time.OffsetDateTime;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.HashMap;
import java.util.HashSet;
import java.util.Iterator;
import java.util.List;
import java.util.Map;
import java.util.Optional;
import java.util.Set;
import java.util.concurrent.ConcurrentHashMap;
import java.util.concurrent.CountDownLatch;
import java.util.concurrent.TimeUnit;
import java.util.concurrent.atomic.AtomicInteger;
import java.util.regex.Matcher;
import java.util.regex.Pattern;
import java.util.stream.Collectors;
import java.util.stream.Stream;
import java.util.stream.StreamSupport;
import javax.annotation.Nullable;
import lombok.extern.slf4j.Slf4j;
import org.apache.commons.collections4.CollectionUtils;
import org.apache.commons.collections4.MapUtils;
import org.apache.commons.lang3.StringUtils;
import org.yb.ybc.CloudStoreSpec;
import org.yb.ybc.ProxyConfig;
import play.libs.Json;

@Singleton
@Slf4j
public class GCPUtil implements CloudUtil {

  @Inject RuntimeConfGetter runtimeConfGetter;

  public static final String GCS_CREDENTIALS_JSON_FIELDNAME = "GCS_CREDENTIALS_JSON";
  private static final String GS_PROTOCOL_PREFIX = "gs://";
  private static final String HTTPS_PROTOCOL_PREFIX = "https://storage.googleapis.com/";
  // Well-known link-local metadata endpoint (AWS IMDS / cloud metadata), not a configurable value.
  // Used to build the external_account credential_source and to recognize IMDS-reach failures.
  private static final String AWS_IMDS_ADDRESS = "169.254.169.254";
  private static final String PRICING_JSON_URL =
      "https://downloads.yugabyte.com/gcp_price_list/pricelist_gcp.json";

  public static final String YBC_GOOGLE_APPLICATION_CREDENTIALS_FIELDNAME =
      "GOOGLE_APPLICATION_CREDENTIALS";

  public static final String YBC_GOOGLE_IAM_FIELDNAME = "USE_GOOGLE_IAM";

  private static JsonNode PRICE_JSON = null;
  private static final String IMAGE_PREFIX = "CP-COMPUTEENGINE-VMIMAGE-";
  private static final int DELETE_STORAGE_BATCH_REQUEST_SIZE = 100;

  public static final String NETWORK_SELFLINK =
      "https://www.googleapis.com/compute/v1/projects/%s/global/networks/%s";
  public static final String SUBNETWORK_SELFLINK =
      "https://www.googleapis.com/compute/v1/projects/%s/regions/%s/subnetworks/%s";

  public static final List<String> YB_DEFAULT_INSTANCE_TAGS = Arrays.asList("cluster-server");

  /** The project of the provider's VPC network: the shared VPC host project when there is one. */
  public static String getVpcProject(GCPCloudInfo cloudInfo) {
    return StringUtils.isNotEmpty(cloudInfo.getSharedVPCProject())
        ? cloudInfo.getSharedVPCProject()
        : cloudInfo.getGceProject();
  }

  /** The provider's VPC network, or an empty string when YBA creates the network. */
  public static String getVpcNetwork(GCPCloudInfo cloudInfo) {
    if (cloudInfo.getVpcType() == VPCType.EXISTING) {
      return cloudInfo.getDestVpcId();
    }
    if (cloudInfo.getVpcType() == VPCType.HOSTVPC) {
      return cloudInfo.getHostVpcId();
    }
    return "";
  }

  public static final String ENFORCEMENT_BEFORE_CLASSIC_FIREWALL = "BEFORE_CLASSIC_FIREWALL";
  public static final String ENFORCEMENT_AFTER_CLASSIC_FIREWALL = "AFTER_CLASSIC_FIREWALL";

  public static final String INSTANCE_LIST_PERMISSION = "compute.instances.list";

  public static String[] getSplitLocationValue(String location) {
    int prefixLength =
        location.startsWith(GS_PROTOCOL_PREFIX)
            ? GS_PROTOCOL_PREFIX.length()
            : (location.startsWith(HTTPS_PROTOCOL_PREFIX) ? HTTPS_PROTOCOL_PREFIX.length() : 0);

    location = location.substring(prefixLength);
    return location.split("/", 2);
  }

  @Override
  public void checkConfigTypeAndBackupLocationSame(String backupLocation) {
    if (!(backupLocation.startsWith(GS_PROTOCOL_PREFIX)
        || backupLocation.startsWith(HTTPS_PROTOCOL_PREFIX))) {
      throw new PlatformServiceException(PRECONDITION_FAILED, "Not a GCS location");
    }
  }

  @Override
  public boolean isIamEnabled(CustomerConfig config) {
    return ((CustomerConfigStorageGCSData) config.getDataObject()).useGcpIam;
  }

  @Override
  public CloudLocationInfo getCloudLocationInfo(
      String region, CustomerConfigData configData, @Nullable String backupLocation) {
    CustomerConfigStorageGCSData s3Data = (CustomerConfigStorageGCSData) configData;
    Map<String, String> configRegionLocationsMap = getRegionLocationsMap(configData);
    String configLocation = configRegionLocationsMap.getOrDefault(region, s3Data.backupLocation);
    String[] backupSplitLocations =
        getSplitLocationValue(
            StringUtils.isBlank(backupLocation) ? configLocation : backupLocation);
    String[] configSplitLocations = getSplitLocationValue(configLocation);
    String bucket = configSplitLocations.length > 0 ? configSplitLocations[0] : "";
    String cloudPath = backupSplitLocations.length > 1 ? backupSplitLocations[1] : "";
    return new CloudLocationInfo(bucket, cloudPath);
  }

  /**
   * Whether cross-cloud federation is turned on for YBA's own access to this bucket (YBA on AWS,
   * bucket on GCP); the DB nodes' access does not read it. BackupHelper also leaves it unused on a
   * GCP host: a YBA on GCP must take the native path, since the external_account credential_source
   * is AWS IMDS, which does not exist there.
   */
  public static boolean isCrossCloudFederationConfig(CustomerConfigStorageGCSData gcsData) {
    return gcsData != null && gcsData.useCrossCloudFederation;
  }

  /**
   * A federation config with no audience yet, as at config create or edit. YBA cannot check its
   * bucket: getStorageService would fall back to YBA's own credentials, the wrong identity.
   */
  public static boolean isUnresolvedFederationConfig(CustomerConfigStorageGCSData gcsData) {
    return gcsData.useGcpIam
        && isCrossCloudFederationConfig(gcsData)
        && StringUtils.isBlank(gcsData.crossCloudFederationAudience);
  }

  public static Storage getStorageService(CustomerConfigStorageGCSData gcsData) throws IOException {
    if (gcsData.useGcpIam) {
      if (isCrossCloudFederationConfig(gcsData)
          && StringUtils.isNotBlank(gcsData.crossCloudFederationAudience)) {
        // Cross-cloud WIF: build external_account creds in-process from the audience. YBA uses its
        // own AWS instance identity (must be bound to the bucket's WIF principalSet).
        // GoogleCredentials.fromStream dispatches on the "external_account" type.
        try (InputStream is =
            new ByteArrayInputStream(
                buildExternalAccountJson(gcsData.crossCloudFederationAudience)
                    .getBytes(StandardCharsets.UTF_8))) {
          return getStorageService(is, null);
        }
      }
      return getStorageService();
    } else {
      try (InputStream is =
          new ByteArrayInputStream(gcsData.gcsCredentialsJson.getBytes(StandardCharsets.UTF_8))) {
        return getStorageService(is, null);
      }
    }
  }

  // Classpath location of the external_account template shared with node-agent. node-agent/build.sh
  // stages a copy of this same file into the node-agent templates, so YBA and the DB node render
  // identical credential JSON from one source.
  private static final String GCP_FED_CREDS_TEMPLATE = "federation/gcp-fed-creds.json.j2";

  /**
   * Builds the GCP external_account (Workload Identity Federation) credential JSON by loading the
   * shared {@code gcp-fed-creds.json.j2} template and substituting the audience, so YBA and the DB
   * node (which renders the same file) federate identically.
   */
  static String buildExternalAccountJson(String audience) {
    String template;
    try (InputStream is =
        GCPUtil.class.getClassLoader().getResourceAsStream(GCP_FED_CREDS_TEMPLATE)) {
      if (is == null) {
        throw new IllegalStateException("Missing classpath resource: " + GCP_FED_CREDS_TEMPLATE);
      }
      template = new String(is.readAllBytes(), StandardCharsets.UTF_8);
    } catch (IOException e) {
      throw new RuntimeException("Failed to load " + GCP_FED_CREDS_TEMPLATE, e);
    }
    // Only {{ audience }} varies; {region} stays literal (the GCP auth library fills it in). A
    // plain
    // substitution matches node-agent's gonja rendering of the same file byte for byte.
    return template.replace("{{ audience }}", audience);
  }

  /**
   * Whether Google's application default credentials, which {@link #getStorageService()} uses for a
   * GCP IAM config, resolve on this host. On a YBA that is not on GCP they usually do not.
   */
  public boolean hostHasGcpCredentials() {
    try {
      GoogleCredentials.getApplicationDefault();
      return true;
    } catch (Exception e) {
      log.info(
          "Google application default credentials do not resolve on this host: {}", e.getMessage());
      return false;
    }
  }

  public static Storage getStorageService() {
    return StorageOptions.getDefaultInstance().getService();
  }

  public static Storage getStorageService(InputStream is, RetrySettings retrySettings)
      throws IOException {
    Credentials credentials = GoogleCredentials.fromStream(is);
    StorageOptions.Builder storageOptions = StorageOptions.newBuilder().setCredentials(credentials);

    if (retrySettings != null) {
      storageOptions.setRetrySettings(retrySettings);
    }

    return storageOptions.build().getService();
  }

  @Override
  public boolean deleteKeyIfExists(CustomerConfigData configData, String defaultBackupLocation) {
    CustomerConfigStorageGCSData gcsData = (CustomerConfigStorageGCSData) configData;
    CloudLocationInfo cLInfo =
        getCloudLocationInfo(
            YbcBackupUtil.DEFAULT_REGION_STRING, configData, defaultBackupLocation);
    String bucketName = cLInfo.bucket;
    String objectPrefix = cLInfo.cloudPath;
    String keyLocation =
        objectPrefix.substring(0, objectPrefix.lastIndexOf('/')) + KEY_LOCATION_SUFFIX;
    try {
      Storage storage = getStorageService(gcsData);
      boolean deleted = storage.delete(bucketName, keyLocation);
      if (!deleted) {
        log.info("Specified Location " + keyLocation + " does not contain objects");
      } else {
        log.debug("Retrieved blobs info for bucket " + bucketName + " with prefix " + keyLocation);
      }
    } catch (Exception e) {
      log.error("Error while deleting key object at location: {}", keyLocation, e);
      return false;
    }
    return true;
  }

  private void tryListObjects(Storage storage, String bucket, String prefix) {
    List<Storage.BlobListOption> options =
        new ArrayList<>(
            Arrays.asList(
                Storage.BlobListOption.currentDirectory(), Storage.BlobListOption.pageSize(1)));
    if (StringUtils.isNotBlank(prefix)) {
      options.add(Storage.BlobListOption.prefix(prefix));
      storage.list(bucket, options.toArray(new Storage.BlobListOption[0]));
    } else {
      storage.list(bucket, options.toArray(new Storage.BlobListOption[0]));
    }
  }

  /**
   * True only when a GCS call failed because YBA could not assume the node's federated identity or
   * reach the AWS token endpoint (e.g. YBA is not on AWS). Deliberately narrow: real GCS errors
   * (bucket missing, permission denied) do NOT match, so the precheck stays strict on them.
   */
  private static boolean isFederationIdentityFailure(Throwable t) {
    for (Throwable c = t; c != null; c = c.getCause()) {
      String msg = c.getMessage();
      if (msg != null
          && (msg.contains("AWS Session Token")
              || msg.contains("AWS security credentials")
              || msg.contains("Unable to load AWS")
              || msg.contains(AWS_IMDS_ADDRESS))) {
        return true;
      }
    }
    return false;
  }

  @Override
  public boolean canCredentialListObjects(
      CustomerConfigData configData, Map<String, String> regionLocationsMap) {
    boolean isGcsIam =
        configData instanceof CustomerConfigStorageGCSData
            && ((CustomerConfigStorageGCSData) configData).useGcpIam;
    if (isGcsIam && isUnresolvedFederationConfig((CustomerConfigStorageGCSData) configData)) {
      // YBC checks the bucket on the node.
      return true;
    }
    if (MapUtils.isEmpty(regionLocationsMap)) {
      return true;
    }
    try {
      CustomerConfigStorageGCSData gcsData = (CustomerConfigStorageGCSData) configData;
      Storage storage = getStorageService(gcsData);
      for (Map.Entry<String, String> entry : regionLocationsMap.entrySet()) {
        String region = entry.getKey();
        String location = entry.getValue();
        try {
          CloudLocationInfo cLInfo = getCloudLocationInfo(region, configData, location);
          String bucketName = cLInfo.bucket;
          String prefix = cLInfo.cloudPath;
          tryListObjects(storage, bucketName, prefix);
        } catch (Exception e) {
          if (isGcsIam && isFederationIdentityFailure(e)) {
            // YBA cannot assume the node's federated identity (e.g. YBA is not on AWS, so it cannot
            // fetch an AWS session token). Defer authoritative validation to the DB node / YBC. A
            // real GCS error (bucket missing, permission denied) falls through and fails the check.
            log.warn(
                "YBA cannot federate to list objects for GCS config at {} (deferring to node): {}",
                location,
                e.getMessage());
            return true;
          }
          log.error(
              String.format(
                  "GCP Credential cannot list objects in the specified backup location %s",
                  location),
              e);
          return false;
        }
      }
      return true;
    } catch (StorageException | IOException e) {
      if (isGcsIam) {
        log.warn(
            "YBA could not build a GCS client for the federated config (deferring to node): {}",
            e.getMessage());
        return true;
      }
      log.error("Failed to create GCS client", e.getMessage());
      return false;
    }
  }

  @Override
  public void checkListObjectsWithYbcSuccessMarkerCloudStore(
      CustomerConfigData configData, YbcBackupResponse.ResponseCloudStoreSpec csSpec) {
    boolean isGcsIam =
        configData instanceof CustomerConfigStorageGCSData
            && ((CustomerConfigStorageGCSData) configData).useGcpIam;
    if (isGcsIam && isUnresolvedFederationConfig((CustomerConfigStorageGCSData) configData)) {
      // YBC checks the bucket on the node.
      return;
    }
    Map<String, ResponseCloudStoreSpec.BucketLocation> regionPrefixesMap =
        csSpec.getBucketLocationsMap();
    Map<String, String> configRegions = getRegionLocationsMap(configData);
    try {
      Storage storage = getStorageService((CustomerConfigStorageGCSData) configData);
      for (Map.Entry<String, ResponseCloudStoreSpec.BucketLocation> regionPrefix :
          regionPrefixesMap.entrySet()) {
        if (configRegions.containsKey(regionPrefix.getKey())) {
          // Use "cloudDir" of success marker as object prefix
          String prefix = regionPrefix.getValue().cloudDir;
          // Use config's bucket for bucket name
          String bucketName = getCloudLocationInfo(regionPrefix.getKey(), configData, null).bucket;
          log.debug("Trying object listing with GCS bucket {} and prefix {}", bucketName, prefix);
          try {
            tryListObjects(storage, bucketName, prefix);
          } catch (Exception e) {
            if (isGcsIam && isFederationIdentityFailure(e)) {
              // YBA cannot assume the node's federated identity; defer to YBC. A real GCS error
              // falls through and fails.
              log.warn(
                  "YBA cannot federate to list the YBC success marker (deferring to node): {}",
                  e.getMessage());
              return;
            }
            String msg =
                String.format(
                    "Cannot list objects in cloud location with bucket %s and cloud directory %s",
                    bucketName, prefix);
            log.error(msg, e);
            throw new PlatformServiceException(
                PRECONDITION_FAILED, msg + ": " + e.getLocalizedMessage());
          }
        }
      }
    } catch (StorageException | IOException e) {
      if (isGcsIam) {
        log.warn(
            "YBA could not build a GCS client for the federated config (deferring to node): {}",
            e.getMessage());
        return;
      }
      throw new PlatformServiceException(
          PRECONDITION_FAILED, "Failed to create GCS client: " + e.getLocalizedMessage());
    }
  }

  public boolean deleteStorage(
      CustomerConfigData configData, Map<String, List<String>> backupRegionLocationsMap) {
    for (Map.Entry<String, List<String>> backupRegionLocations :
        backupRegionLocationsMap.entrySet()) {
      String region = backupRegionLocations.getKey();
      try {
        Storage storage = getStorageService((CustomerConfigStorageGCSData) configData);
        for (String backupLocation : backupRegionLocations.getValue()) {
          CloudLocationInfo cLInfo = getCloudLocationInfo(region, configData, backupLocation);
          String bucketName = cLInfo.bucket;
          String objectPrefix = cLInfo.cloudPath;
          try {
            Page<Blob> blobs =
                storage.list(
                    bucketName,
                    BlobListOption.pageSize(DELETE_STORAGE_BATCH_REQUEST_SIZE),
                    BlobListOption.prefix(objectPrefix));
            log.debug("Deleting blobs at location: {}", backupLocation);
            String nextPageToken = null;
            do {
              deleteBlob(storage, blobs, backupLocation);
              nextPageToken = blobs.getNextPageToken();
              if (nextPageToken != null) {
                blobs =
                    storage.list(
                        bucketName,
                        BlobListOption.pageSize(DELETE_STORAGE_BATCH_REQUEST_SIZE),
                        BlobListOption.prefix(objectPrefix),
                        BlobListOption.pageToken(nextPageToken));
              }
            } while (nextPageToken != null);
          } catch (StorageException | InterruptedException e) {
            log.error(
                "Error occured while deleting objects at location {}. Error {}",
                backupLocation,
                e.getMessage());
            return false;
          }
        }
      } catch (StorageException | IOException | PlatformServiceException e) {
        log.error(" Error occured while deleting objects in GCS: {}", e.getMessage());
        return false;
      }
    }
    return true;
  }

  private void deleteBlob(Storage storage, Page<Blob> blobs, String backupLocation)
      throws InterruptedException {
    if (blobs == null) {
      return;
    }
    List<Blob> blobsList =
        StreamSupport.stream(blobs.getValues().spliterator(), false).collect(Collectors.toList());
    if (blobsList.isEmpty()) {
      return;
    }
    int retryCount = runtimeConfGetter.getGlobalConf(GlobalConfKeys.gcpBlobDeleteRetryCount);
    Set<Blob> blobsToDelete = ConcurrentHashMap.newKeySet();
    blobsToDelete.addAll(blobsList);
    while (retryCount-- > 0 && !blobsToDelete.isEmpty()) {
      CountDownLatch blobDeletionWaitBarrier = new CountDownLatch(blobsToDelete.size());
      StorageBatch storageBatch = storage.batch();
      Set<Blob> failedToDeleteBlobs = ConcurrentHashMap.newKeySet();
      blobsToDelete.stream()
          .forEach(
              blob -> {
                if (blob != null) {
                  storageBatch
                      .delete(blob.getBlobId())
                      .notify(
                          new BatchResult.Callback<>() {
                            @Override
                            public void success(Boolean result) {
                              blobDeletionWaitBarrier.countDown();
                            }

                            @Override
                            public void error(StorageException exception) {
                              log.error("Error deleting blob: ", exception);
                              failedToDeleteBlobs.add(blob);
                              blobDeletionWaitBarrier.countDown();
                            }
                          });
                }
              });

      storageBatch.submit();
      if (!blobDeletionWaitBarrier.await(30, TimeUnit.MINUTES)) {
        log.error("Timed out waiting for objects at location {} to get deleted", backupLocation);
        blobsToDelete.forEach(
            blob -> {
              if (blob.exists()) {
                failedToDeleteBlobs.add(blob);
              }
            });
      }
      if (failedToDeleteBlobs.size() > 0) {
        log.error(
            "Encountered failures deleting {} blobs at location {}",
            failedToDeleteBlobs.size(),
            backupLocation);
        // Retry the failed blobs
        blobsToDelete.clear();
        log.info(
            "Retrying the {} failed blobs at location {}",
            failedToDeleteBlobs.size(),
            backupLocation);
        blobsToDelete.addAll(failedToDeleteBlobs);
      } else {
        blobsToDelete.clear();
      }
    }
    if (!blobsToDelete.isEmpty()) {
      throw new PlatformServiceException(
          INTERNAL_SERVER_ERROR,
          String.format("Encountered failures deleting objects at location %s", backupLocation));
    }
  }

  @Override
  // This method is in use by ReleaseManager code, which does not contain config location in
  // CustomerConfigData object. Such case would not be allowed for UI generated customer config.
  public InputStream getCloudFileInputStream(CustomerConfigData configData, String cloudPath)
      throws Exception {
    Storage storage = getStorageService((CustomerConfigStorageGCSData) configData);
    String[] splitLocation = getSplitLocationValue(cloudPath);
    String bucketName = splitLocation[0];
    String objectPrefix = splitLocation[1];
    Blob blob = storage.get(bucketName, objectPrefix);
    if (blob == null) {
      throw new PlatformServiceException(
          INTERNAL_SERVER_ERROR, "No blob was found at the specified location: " + cloudPath);
    }
    return Channels.newInputStream(blob.reader());
  }

  @Override
  public ProxyConfig createYbcProxyConfig(Universe universe, CustomerConfigData configData) {
    return null;
  }

  /*
   * For GCS location like gs://bucket/suffix,
   * splitLocation[0] is equal to bucket
   * splitLocation[1] is equal to the suffix part of string
   */
  @Override
  public boolean checkFileExists(
      CustomerConfigData configData,
      Set<String> locations,
      String fileName,
      boolean checkExistsOnAll) {
    boolean isGcsIam =
        configData instanceof CustomerConfigStorageGCSData
            && ((CustomerConfigStorageGCSData) configData).useGcpIam;
    if (isGcsIam && isUnresolvedFederationConfig((CustomerConfigStorageGCSData) configData)) {
      // Federation backups are always YBC, so report present and let YBC on the node check.
      return true;
    }
    try {
      Storage storage = getStorageService((CustomerConfigStorageGCSData) configData);
      AtomicInteger count = new AtomicInteger(0);
      return locations.stream()
          .map(
              l -> {
                CloudLocationInfo cLInfo =
                    getCloudLocationInfo(YbcBackupUtil.DEFAULT_REGION_STRING, configData, l);
                String bucketName = cLInfo.bucket;

                // This is the absolute location inside the GS bucket to get the file
                String objectSuffix =
                    StringUtils.isNotBlank(cLInfo.cloudPath)
                        ? BackupUtil.getPathWithPrefixSuffixJoin(cLInfo.cloudPath, fileName)
                        : fileName;
                Blob blob = storage.get(bucketName, objectSuffix);
                if (blob != null && blob.exists()) {
                  count.incrementAndGet();
                }
                return count;
              })
          .anyMatch(i -> checkExistsOnAll ? (i.get() == locations.size()) : (i.get() == 1));
    } catch (Exception e) {
      if (isGcsIam && isFederationIdentityFailure(e)) {
        // YBA cannot assume the node's federated identity; defer to YBC. A real GCS error still
        // falls through and is thrown below.
        log.warn(
            "YBA cannot federate to check file existence (deferring to node): {}", e.getMessage());
        return true;
      }
      if (e instanceof IOException) {
        throw new RuntimeException("Error checking files on locations", e);
      }
      throw (e instanceof RuntimeException)
          ? (RuntimeException) e
          : new RuntimeException("Error checking files on locations", e);
    }
  }

  @Override
  public CloudStoreSpec createCloudStoreSpec(
      String region,
      String commonDir,
      String previousBackupLocation,
      CustomerConfigData configData,
      Universe universe) {
    CustomerConfigStorageGCSData gcsData = (CustomerConfigStorageGCSData) configData;
    CloudLocationInfo csInfo = getCloudLocationInfo(region, configData, "");
    String bucket = csInfo.bucket;
    String cloudDir =
        StringUtils.isNotBlank(csInfo.cloudPath)
            ? BackupUtil.getPathWithPrefixSuffixJoin(csInfo.cloudPath, commonDir)
            : commonDir;
    cloudDir = StringUtils.isNotBlank(cloudDir) ? BackupUtil.appendSlash(cloudDir) : "";
    String previousCloudDir = "";
    if (StringUtils.isNotBlank(previousBackupLocation)) {
      csInfo = getCloudLocationInfo(region, configData, previousBackupLocation);
      previousCloudDir =
          StringUtils.isNotBlank(csInfo.cloudPath)
              ? BackupUtil.appendSlash(csInfo.cloudPath)
              : previousCloudDir;
    }
    Map<String, String> gcsCredsMap = createCredsMapYbc(gcsData);
    return YbcBackupUtil.buildCloudStoreSpec(
        bucket, cloudDir, previousCloudDir, gcsCredsMap, Util.GCS);
  }

  // In case of Restore - cloudDir is picked from success marker
  // In case of Success marker download - cloud Dir is the location provided by user in API
  @Override
  public CloudStoreSpec createRestoreCloudStoreSpec(
      String region,
      String cloudDir,
      CustomerConfigData configData,
      boolean isDsm,
      Universe universe) {
    CustomerConfigStorageGCSData gcsData = (CustomerConfigStorageGCSData) configData;
    CloudLocationInfo csInfo = getCloudLocationInfo(region, configData, "");
    String bucket = csInfo.bucket;
    Map<String, String> gcsCredsMap = createCredsMapYbc(gcsData);
    if (isDsm) {
      String location = getCloudLocationInfo(region, configData, cloudDir).cloudPath;
      return YbcBackupUtil.buildCloudStoreSpec(
          bucket, BackupUtil.appendSlash(location), "", gcsCredsMap, Util.GCS);
    }
    return YbcBackupUtil.buildCloudStoreSpec(bucket, cloudDir, "", gcsCredsMap, Util.GCS);
  }

  private Map<String, String> createCredsMapYbc(CustomerConfigData configData) {
    CustomerConfigStorageGCSData gcsData = (CustomerConfigStorageGCSData) configData;
    Map<String, String> gcsCredsMap = new HashMap<>();
    if (StringUtils.isNotBlank(gcsData.gcsCredentialsJson)) {
      gcsCredsMap.put(YBC_GOOGLE_APPLICATION_CREDENTIALS_FIELDNAME, gcsData.gcsCredentialsJson);
    } else if (gcsData.useGcpIam) {
      // useGcpIam: GKE workload identity or cross-cloud federation both resolve via YBC's default
      // credentials chain (GOOGLE_APPLICATION_CREDENTIALS set on the node) = the IAM path.
      gcsCredsMap.put(YBC_GOOGLE_IAM_FIELDNAME, "true");
    } else {
      throw new RuntimeException(
          "Neither 'GCS_CREDENTIALS_JSON' nor 'USE_GCP_IAM' are present in the backup config.");
    }
    return gcsCredsMap;
  }

  public List<String> listBuckets(CustomerConfigData configData) {
    List<String> bucketList = new ArrayList<>();
    try {
      CustomerConfigStorageGCSData gcsData = (CustomerConfigStorageGCSData) configData;
      if (StringUtils.isBlank(gcsData.gcsCredentialsJson)) {
        return bucketList;
      }
      Storage gcsClient = getStorageService(gcsData);
      BucketListOption options = BucketListOption.pageSize(100);
      Page<Bucket> buckets = gcsClient.list(options);
      Iterator<Bucket> bucketIterator = buckets.iterateAll().iterator();
      bucketIterator.forEachRemaining(bI -> bucketList.add(bI.getName()));
    } catch (StorageException e) {
      log.error("Error retrieving list of buckets");
    } catch (IOException e) {
      log.error("Error creating GCS client");
    }
    return bucketList;
  }

  public Map<String, String> getRegionLocationsMap(CustomerConfigData configData) {
    Map<String, String> regionLocationsMap = new HashMap<>();
    CustomerConfigStorageGCSData gcsData = (CustomerConfigStorageGCSData) configData;
    if (CollectionUtils.isNotEmpty(gcsData.regionLocations)) {
      gcsData.regionLocations.stream()
          .forEach(rL -> regionLocationsMap.put(rL.region, rL.location));
    }
    regionLocationsMap.put(YbcBackupUtil.DEFAULT_REGION_STRING, gcsData.backupLocation);
    return regionLocationsMap;
  }

  public static Double getGcpSpotPrice(String region, String instanceType) {
    instanceType = IMAGE_PREFIX + instanceType + "-preemptible";
    instanceType = instanceType.toUpperCase();

    try {
      // Fetch prices only once
      if (PRICE_JSON == null) {
        URL url = new URL(PRICING_JSON_URL);
        HttpURLConnection con = (HttpURLConnection) url.openConnection();
        con.setRequestMethod("GET");
        con.connect();
        try (BufferedReader in = new BufferedReader(new InputStreamReader(con.getInputStream()))) {
          String inputLine;
          StringBuffer content = new StringBuffer();
          while ((inputLine = in.readLine()) != null) {
            content.append(inputLine);
          }
          JsonNode response = Json.mapper().readTree(content.toString());
          PRICE_JSON = response.get("gcp_price_list");
        }
      }
      JsonNode prices = PRICE_JSON.findValue(instanceType);
      Double spotPrice = prices.findValue(region).asDouble();
      log.info(
          "GCP spot price for instance {} in region {} is {}", instanceType, region, spotPrice);
      return spotPrice;
    } catch (Exception e) {
      log.error("Fetch gcp spot prices failed with error {}", e.getMessage());
    }
    return Double.NaN;
  }

  /**
   * Validates create permission on the GCP configuration on default region and other regions, apart
   * from other permissions if specified.
   */
  @Override
  public void validate(CustomerConfigData configData, List<ExtraPermissionToValidate> permissions)
      throws Exception {
    CustomerConfigStorageGCSData gcsData = (CustomerConfigStorageGCSData) configData;
    if (!StringUtils.isEmpty(gcsData.gcsCredentialsJson)) {
      Storage storage = null;
      try {
        storage = getStorageService(gcsData);
      } catch (IOException ex) {
        throw new PlatformServiceException(
            EXPECTATION_FAILED, "Error while creating Storage service from GCS Data!");
      }

      validateOnLocation(
          storage,
          YbcBackupUtil.DEFAULT_REGION_STRING,
          configData,
          permissions,
          gcsData.immutableStorage);

      if (CollectionUtils.isNotEmpty(gcsData.regionLocations)) {
        for (RegionLocations location : gcsData.regionLocations) {
          if (StringUtils.isEmpty(location.region)) {
            throw new PlatformServiceException(
                EXPECTATION_FAILED, "Region of a location cannot be empty.");
          }

          validateOnLocation(
              storage, location.region, configData, permissions, gcsData.immutableStorage);
        }
      }
    } else {
      throw new PlatformServiceException(
          BAD_REQUEST,
          "CRUD Validation for GCP Backup Configuration not carried out"
              + " because JSON Credentials are null.");
    }
  }

  /**
   * Validates create and delete permissions on a bucket, apart from read or list permissions if
   * specified. For immutable storage, only checks that the prefix can be listed.
   */
  public void validateOnBucket(
      Storage storage,
      String bucketName,
      String prefix,
      List<ExtraPermissionToValidate> permissions,
      boolean immutableStorage) {
    Optional<ExtraPermissionToValidate> unsupportedPermission =
        permissions.stream()
            .filter(
                permission ->
                    permission != ExtraPermissionToValidate.READ
                        && permission != ExtraPermissionToValidate.LIST)
            .findAny();

    if (unsupportedPermission.isPresent()) {
      throw new PlatformServiceException(
          BAD_REQUEST,
          "Unsupported permission "
              + unsupportedPermission.get().toString()
              + " validation is not supported!");
    }

    // An immutable bucket may be read-only to YBA, such as one shared only for restores, so only
    // list it, as YBC does before a restore. Writes are left to the backups' own prechecks,
    // such as YBC's write test on the DB nodes before a YBC backup.
    if (immutableStorage) {
      tryListObjects(storage, bucketName, prefix);
      return;
    }

    String fileName = getRandomUUID().toString() + ".txt";
    String completeFileName = BackupUtil.getPathWithPrefixSuffixJoin(prefix, fileName);

    createObject(storage, bucketName, DUMMY_DATA, completeFileName);

    if (permissions.contains(ExtraPermissionToValidate.READ)) {
      validateReadBlob(storage, bucketName, completeFileName, DUMMY_DATA);
    }

    if (permissions.contains(ExtraPermissionToValidate.LIST)) {
      validateListBlobs(storage, bucketName, completeFileName);
    }

    validateDelete(storage, bucketName, completeFileName);
  }

  /** Validates a GCP backup location, as {@link #validateOnBucket} does. */
  private void validateOnLocation(
      Storage storage,
      String region,
      CustomerConfigData configData,
      List<ExtraPermissionToValidate> permissions,
      boolean immutableStorage) {
    CloudLocationInfo cLInfo = getCloudLocationInfo(region, configData, null);
    validateOnBucket(storage, cLInfo.bucket, cLInfo.cloudPath, permissions, immutableStorage);
  }

  /**
   * Deletes the given fileName from the container. Checks absence of deleted blob via read
   * operation. Throws exception in case anything fails, hence validating.
   */
  private void validateDelete(Storage storage, String bucketName, String fileName) {
    if (!storage.delete(BlobId.of(bucketName, fileName))) {
      throw new PlatformServiceException(
          EXPECTATION_FAILED,
          "Deletion of test blob " + fileName + " could not proceed because it was not found.");
    }
    if (containsBlobWithName(storage, bucketName, fileName)) {
      throw new PlatformServiceException(
          EXPECTATION_FAILED, "Deleted blob \"" + fileName + "\" is still in the bucket.");
    }
  }

  /** Checks if the given fileName blob's existence can be verified via the list operation. */
  private void validateListBlobs(Storage storage, String bucketName, String fileName) {
    if (!listContainsBlobWithName(storage, bucketName, fileName)) {
      throw new PlatformServiceException(
          EXPECTATION_FAILED, "Created blob with name \"" + fileName + "\" not found in list.");
    }
  }

  private boolean listContainsBlobWithName(Storage storage, String bucketName, String fileName) {
    Optional<Blob> blob =
        StreamSupport.stream(
                storage
                    .list(
                        bucketName,
                        new Storage.BlobListOption[] {Storage.BlobListOption.prefix(fileName)})
                    .iterateAll()
                    .spliterator(),
                false)
            .filter(b -> b.getName().equals(fileName))
            .findAny();
    return blob.isPresent();
  }

  private boolean containsBlobWithName(Storage storage, String bucketName, String fileName) {
    return storage.get(bucketName, fileName) != null;
  }

  private void createObject(Storage storage, String bucketName, String content, String fileName) {
    storage.create(
        BlobInfo.newBuilder(BlobId.of(bucketName, fileName)).setContentType("text/plain").build(),
        content.getBytes());
  }

  private void validateReadBlob(
      Storage storage, String bucketName, String fileName, String content) {
    String readString = readBlob(storage, bucketName, fileName, content.getBytes().length);
    if (!readString.equals(content)) {
      throw new PlatformServiceException(
          EXPECTATION_FAILED,
          "Error reading test blob "
              + fileName
              + ", expected: \""
              + content
              + "\", got: \""
              + readString
              + "\"");
    }
  }

  private String readBlob(Storage storage, String bucketName, String fileName, int bytesToRead) {
    byte[] readBytes = storage.readAllBytes(bucketName, fileName);
    return new String(readBytes);
  }

  public void addSpotInstanceUniverseStatus(
      UniverseInterruptionResult result,
      NodeDetails nodeDetails,
      Universe universe,
      Provider provider) {
    GCPCloudInfo primaryGcpInfo = provider.getDetails().getCloudInfo().getGcp();
    String startTime = universe.getCreationDate().toInstant().toString().substring(0, 10);
    result.addNodeStatus(
        nodeDetails.nodeName,
        isSpotInstanceInterrupted(
                nodeDetails.nodeName, nodeDetails.getZone(), startTime, primaryGcpInfo)
            ? InterruptionStatus.Interrupted
            : InterruptionStatus.NotInterrupted);
  }

  private boolean isSpotInstanceInterrupted(
      String instanceName, String zone, String startTime, GCPCloudInfo gcpInfo) {
    try {
      String project = gcpInfo.getGceProject();
      String logName =
          String.format("logName=projects/%s/logs", project)
              + "/cloudaudit.googleapis.com%2Fsystem_event";
      String logFilter =
          String.format(
              "resource.labels.zone=%s AND "
                  + "%s AND "
                  + "protoPayload.methodName=compute.instances.preempted AND timestamp>=%s "
                  + "AND protoPayload.resourceName=projects/%s/zones/%s/instances/%s",
              zone, logName, startTime, project, zone, instanceName);

      String path = gcpInfo.getGceApplicationCredentialsPath();
      GoogleCredentials creds = GoogleCredentials.fromStream(new FileInputStream(path));
      try (Logging logging =
          LoggingOptions.newBuilder()
              .setProjectId(project)
              .setCredentials(creds)
              .build()
              .getService()) {
        Page<LogEntry> entries = logging.listLogEntries(EntryListOption.filter(logFilter));
        while (entries != null) {
          for (LogEntry logEntry : entries.iterateAll()) {
            if (logEntry.getPayload().getData().toString().contains("Instance was preempted")) {
              return true;
            }
          }
          entries = entries.getNextPage();
        }
      }
      return false;
    } catch (Exception e) {
      log.error("Failed to fetch interruptions status for GCP instance", e);
      throw new PlatformServiceException(
          INTERNAL_SERVER_ERROR,
          "Fetch interruptions status for GCP instance failed with " + e.getMessage());
    }
  }

  @Override
  public boolean uploadYbaBackup(CustomerConfigData configData, File backup, String backupDir) {
    try {
      CustomerConfigStorageGCSData gcsData = (CustomerConfigStorageGCSData) configData;
      Storage gcsClient = getStorageService(gcsData);
      CloudLocationInfo cLInfo =
          getCloudLocationInfo(YbcBackupUtil.DEFAULT_REGION_STRING, configData, null);
      String blobName =
          Stream.of(stripSlash(cLInfo.cloudPath), backupDir, backup.getName())
              .filter(s -> !s.isEmpty())
              .collect(Collectors.joining("/"));

      BlobInfo blobInfo = BlobInfo.newBuilder(BlobId.of(cLInfo.bucket, blobName)).build();

      // Upload the file
      try (InputStream inputStream = new FileInputStream(backup)) {
        gcsClient.create(blobInfo, inputStream);
      }

      // Upload the marker file gs://bucket/cloudPath/backupDir/.yba_backup_marker
      File markerFile = File.createTempFile("backup_marker", ".txt");
      markerFile.deleteOnExit();
      String markerKey =
          Stream.of(stripSlash(cLInfo.cloudPath), backupDir, YBA_BACKUP_MARKER)
              .filter(s -> !s.isEmpty())
              .collect(Collectors.joining("/"));
      BlobInfo markerBlobInfo = BlobInfo.newBuilder(BlobId.of(cLInfo.bucket, markerKey)).build();
      try (InputStream markerInputStream = new FileInputStream(markerFile)) {
        gcsClient.create(markerBlobInfo, markerInputStream);
      }
      return true;
    } catch (StorageException e) {
      log.error("Error uploading YBA backup", e);
    } catch (IOException e) {
      log.error("Error creating GCS client", e);
    }
    return false;
  }

  @Override
  public String getYbaBackupStorageLocation(CustomerConfigData configData, String backupDir) {
    try {
      CustomerConfigStorageGCSData gcsData = (CustomerConfigStorageGCSData) configData;
      Storage gcsClient = getStorageService(gcsData);
      CloudLocationInfo cLInfo =
          getCloudLocationInfo(YbcBackupUtil.DEFAULT_REGION_STRING, configData, null);
      String location =
          Stream.of(stripSlash(cLInfo.bucket), stripSlash(cLInfo.cloudPath), stripSlash(backupDir))
              .filter(s -> !s.isEmpty())
              .collect(Collectors.joining("/"));
      return String.format("gs://%s", location);
    } catch (Exception e) {
      log.error("Error determining storage location: {}", e);
    }
    return null;
  }

  @Override
  public boolean cleanupUploadedBackups(CustomerConfigData configData, String backupDir) {
    try {
      CustomerConfigStorageGCSData gcsData = (CustomerConfigStorageGCSData) configData;
      Storage gcsClient = getStorageService(gcsData);

      CloudLocationInfo cLInfo =
          getCloudLocationInfo(YbcBackupUtil.DEFAULT_REGION_STRING, configData, null);

      // Get all the backups in the specified bucket/directory
      String prefix =
          Stream.of(stripSlash(cLInfo.cloudPath), backupDir)
              .filter(s -> !s.isEmpty())
              .collect(Collectors.joining("/"));
      Page<Blob> blobs = gcsClient.list(cLInfo.bucket, Storage.BlobListOption.prefix(prefix));
      Pattern backupPattern = Pattern.compile("backup_.*\\.tgz");

      // Collect and sort blobs by last modified date (most recent first)
      List<Blob> sortedBackups =
          StreamSupport.stream(blobs.iterateAll().spliterator(), false)
              .filter(blob -> backupPattern.matcher(blob.getName()).find())
              .sorted(
                  (b1, b2) ->
                      b2.getUpdateTimeOffsetDateTime().compareTo(b1.getUpdateTimeOffsetDateTime()))
              .collect(Collectors.toList());

      log.info("Sorted backups: {} size {}", sortedBackups, sortedBackups.size());

      // Only keep the n most recent backups
      int numKeepBackups =
          runtimeConfGetter.getGlobalConf(GlobalConfKeys.numCloudYbaBackupsRetention);
      if (sortedBackups.size() <= numKeepBackups) {
        log.info(
            "No backups to delete, only {} backups in gs://{}/{}{} less than limit {}",
            sortedBackups.size(),
            cLInfo.bucket,
            StringUtils.isBlank(cLInfo.cloudPath) ? "" : stripSlash(cLInfo.cloudPath) + "/",
            backupDir,
            numKeepBackups);
        return true;
      }

      // Identify backups to delete
      List<Blob> backupsToDelete = sortedBackups.subList(numKeepBackups, sortedBackups.size());

      // Delete the old backups
      for (Blob blob : backupsToDelete) {
        gcsClient.delete(blob.getBlobId());
      }

      log.info(
          "Deleted {} old backup(s) from gs://{}/{}{}",
          backupsToDelete.size(),
          cLInfo.bucket,
          StringUtils.isBlank(cLInfo.cloudPath) ? "" : stripSlash(cLInfo.cloudPath) + "/",
          backupDir);

    } catch (StorageException e) {
      log.warn("Error occurred while deleting objects in GCS: {}", e.getMessage(), e);
      return false;
    } catch (Exception e) {
      log.warn(
          "Unexpected exception while attempting to cleanup GCS YBA backup: {}", e.getMessage(), e);
      return false;
    }
    return true;
  }

  @Override
  public boolean uploadYBDBRelease(
      CustomerConfigData configData, File release, String backupDir, String version) {
    try {
      CustomerConfigStorageGCSData gcsData = (CustomerConfigStorageGCSData) configData;
      Storage gcsClient = getStorageService(gcsData);

      CloudLocationInfo cLInfo =
          getCloudLocationInfo(YbcBackupUtil.DEFAULT_REGION_STRING, configData, null);

      String blobName =
          Stream.of(
                  stripSlash(cLInfo.cloudPath),
                  backupDir,
                  YBDB_RELEASES,
                  version,
                  release.getName())
              .filter(s -> !s.isEmpty())
              .collect(Collectors.joining("/"));

      BlobInfo blobInfo = BlobInfo.newBuilder(BlobId.of(cLInfo.bucket, blobName)).build();

      long startTime = System.nanoTime();

      // Upload the file
      try (InputStream inputStream = new FileInputStream(release)) {
        gcsClient.create(blobInfo, inputStream);
      }

      long endTime = System.nanoTime();
      // Calculate duration in seconds
      double durationInSeconds = (endTime - startTime) / 1_000_000_000.0;
      log.info(
          "Upload of {} to GCS path gs://{}/{} completed in {} seconds",
          release.getName(),
          cLInfo.bucket,
          blobName,
          durationInSeconds);

    } catch (StorageException e) {
      log.error("Error uploading YBDB release {}", release.getName(), e);
      return false;
    } catch (IOException e) {
      log.error("Error accessing file for upload {}", release.getName(), e);
      return false;
    }
    return true;
  }

  @Override
  public List<String> getYbaBackupDirs(CustomerConfigData configData) {
    try {
      CustomerConfigStorageGCSData gcsData = (CustomerConfigStorageGCSData) configData;
      Storage gcsClient = getStorageService(gcsData);

      CloudLocationInfo cLInfo =
          getCloudLocationInfo(YbcBackupUtil.DEFAULT_REGION_STRING, configData, null);
      Set<String> backupDirs = new HashSet<>();
      String prefix =
          Stream.of(stripSlash(cLInfo.cloudPath))
              .filter(s -> !s.isEmpty())
              .collect(Collectors.joining("/"));
      Page<Blob> blobs = gcsClient.list(cLInfo.bucket, Storage.BlobListOption.prefix(prefix));
      for (Blob blob : blobs.iterateAll()) {
        String key = blob.getName();
        String backupDir = extractBackupDirFromKey(key, cLInfo.cloudPath);
        if (StringUtils.isNotBlank(backupDir)) {
          backupDirs.add(backupDir);
        }
      }

      return new ArrayList<>(backupDirs);
    } catch (StorageException e) {
      log.error("GCS error occurred while getting backup dirs: {}", e.getMessage(), e);
    } catch (Exception e) {
      log.error("Unexpected exception while getting backup dirs in GCS: {}", e.getMessage(), e);
    }
    return new ArrayList<>();
  }

  @Override
  public Set<String> getRemoteReleaseVersions(CustomerConfigData configData, String backupDir) {
    try {
      CustomerConfigStorageGCSData gcsData = (CustomerConfigStorageGCSData) configData;
      Storage gcsClient = getStorageService(gcsData);

      CloudLocationInfo cLInfo =
          getCloudLocationInfo(YbcBackupUtil.DEFAULT_REGION_STRING, configData, null);

      // List all blobs in the specified bucket and directory
      Set<String> releaseVersions = new HashSet<>();
      String prefix =
          Stream.of(stripSlash(cLInfo.cloudPath), backupDir, YBDB_RELEASES)
              .filter(s -> !s.isEmpty())
              .collect(Collectors.joining("/"));
      Page<Blob> blobs = gcsClient.list(cLInfo.bucket, Storage.BlobListOption.prefix(prefix));

      for (Blob blob : blobs.iterateAll()) {
        String version = extractReleaseVersion(blob.getName(), backupDir, cLInfo.cloudPath);
        if (version != null) {
          releaseVersions.add(version);
        }
      }

      return releaseVersions;
    } catch (StorageException e) {
      log.error("GCS Error occurred while listing releases: {}", e.getMessage(), e);
    } catch (Exception e) {
      log.error("Unexpected exception while listing releases in GCS: {}", e.getMessage(), e);
    }
    return new HashSet<>();
  }

  public File downloadYbaBackup(CustomerConfigData configData, String backupDir, Path localDir) {
    try {
      CustomerConfigStorageGCSData gcsData = (CustomerConfigStorageGCSData) configData;
      Storage gcsClient = getStorageService(gcsData);
      CloudLocationInfo cLInfo =
          getCloudLocationInfo(YbcBackupUtil.DEFAULT_REGION_STRING, configData, null);
      log.info(
          "Downloading most recent backup in gs://{}/{}{}",
          cLInfo.bucket,
          StringUtils.isBlank(cLInfo.cloudPath) ? "" : stripSlash(cLInfo.cloudPath) + "/",
          backupDir);

      // List all backups
      String prefix =
          Stream.of(stripSlash(cLInfo.cloudPath), backupDir)
              .filter(s -> !s.isEmpty())
              .collect(Collectors.joining("/"));
      Page<Blob> blobs = gcsClient.list(cLInfo.bucket, Storage.BlobListOption.prefix(prefix));
      Blob mostRecentBackup = null;
      String mostRecentBackupName = null;
      Pattern backupPattern = Pattern.compile("backup_.*\\.tgz");
      Matcher matcher = null;

      for (Blob blob : blobs.iterateAll()) {
        // Match the blob name against the regex
        matcher = backupPattern.matcher(blob.getName());
        if (matcher.find()) {
          // Find the most recent backup based on update time
          if (mostRecentBackup == null
              || blob.getUpdateTimeOffsetDateTime()
                  .isAfter(mostRecentBackup.getUpdateTimeOffsetDateTime())) {
            mostRecentBackup = blob;
            mostRecentBackupName = matcher.group();
          }
        }
      }

      if (mostRecentBackup == null) {
        throw new PlatformServiceException(
            BAD_REQUEST, "Could not find YB Anywhere backup in GCS bucket");
      }

      if (!runtimeConfGetter.getGlobalConf(GlobalConfKeys.allowYbaRestoreWithOldBackup)) {
        if (mostRecentBackup
            .getUpdateTimeOffsetDateTime()
            .isBefore(OffsetDateTime.now().minusDays(1))) {
          throw new PlatformServiceException(
              BAD_REQUEST,
              "YB Anywhere restore is not allowed when backup file is more than 1 day old, enable"
                  + " runtime flag yb.yba_backup.allow_restore_with_old_backup to continue");
        }
      }

      log.info(
          "Downloading backup gs://{}/{}",
          mostRecentBackup.getBucket(),
          mostRecentBackup.getName());
      File localFile = localDir.resolve(mostRecentBackupName).toFile();
      Files.createDirectories(localFile.getParentFile().toPath());
      mostRecentBackup.downloadTo(localFile.toPath());
      return localFile;

    } catch (StorageException e) {
      throw new PlatformServiceException(
          INTERNAL_SERVER_ERROR, "GCS error downloading YB Anywhere backup: " + e.getMessage());
    } catch (IOException e) {
      throw new PlatformServiceException(
          INTERNAL_SERVER_ERROR,
          "IO error occurred while downloading YB Anywhere backup: " + e.getMessage());
    }
  }

  public boolean downloadRemoteReleases(
      CustomerConfigData configData,
      Set<String> releaseVersions,
      String releasesPath,
      String backupDir) {
    for (String version : releaseVersions) {
      Path versionPath;
      try {
        versionPath = Files.createDirectories(Path.of(releasesPath, version));
      } catch (Exception e) {
        log.error(
            "Error creating local releases directory for version {}: {}", version, e.getMessage());
        return false;
      }

      // Find all filepaths that match version (x86 and aarch64)
      try {
        CustomerConfigStorageGCSData gcsData = (CustomerConfigStorageGCSData) configData;
        Storage gcsClient = getStorageService(gcsData);
        CloudLocationInfo cLInfo =
            getCloudLocationInfo(YbcBackupUtil.DEFAULT_REGION_STRING, configData, null);

        // Get all blobs in gs://bucket/backupDir/YBDB_RELEASES/version
        String prefix =
            Stream.of(stripSlash(cLInfo.cloudPath), backupDir, YBDB_RELEASES, version)
                .filter(s -> !s.isEmpty())
                .collect(Collectors.joining("/"));
        Page<Blob> releases = gcsClient.list(cLInfo.bucket, Storage.BlobListOption.prefix(prefix));
        for (Blob release : releases.iterateAll()) {
          // Name the local file same as GCS basename (yugabyte-version-arch.tar.gz)
          Path localRelease =
              versionPath.resolve(
                  release.getName().substring(release.getName().lastIndexOf('/') + 1));
          log.info(
              "Attempting to download release from gs://{}/{} to {}",
              cLInfo.bucket,
              release.getName(),
              localRelease);
          release.downloadTo(localRelease);
        }

      } catch (StorageException e) {
        log.error("GCS error occurred while downloading releases: {}", e.getMessage(), e);
        return false;
      } catch (Exception e) {
        log.error(
            "Unexpected exception while downloading releases from GCS: {}", e.getMessage(), e);
        return false;
      }
    }

    return true;
  }
}
