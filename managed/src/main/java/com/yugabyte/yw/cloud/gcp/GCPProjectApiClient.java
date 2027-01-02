package com.yugabyte.yw.cloud.gcp;

import static play.mvc.Http.Status.BAD_REQUEST;
import static play.mvc.Http.Status.FORBIDDEN;
import static play.mvc.Http.Status.INTERNAL_SERVER_ERROR;
import static play.mvc.Http.Status.NOT_FOUND;

import com.fasterxml.jackson.databind.JsonNode;
import com.fasterxml.jackson.databind.ObjectMapper;
import com.google.api.client.googleapis.json.GoogleJsonError;
import com.google.api.client.googleapis.json.GoogleJsonResponseException;
import com.google.api.client.http.HttpBackOffUnsuccessfulResponseHandler;
import com.google.api.client.http.HttpHeaders;
import com.google.api.client.http.HttpRequest;
import com.google.api.client.http.HttpRequestInitializer;
import com.google.api.client.http.HttpTransport;
import com.google.api.client.http.javanet.NetHttpTransport;
import com.google.api.client.json.gson.GsonFactory;
import com.google.api.client.util.ExponentialBackOff;
import com.google.api.gax.core.FixedCredentialsProvider;
import com.google.api.services.cloudresourcemanager.CloudResourceManager;
import com.google.api.services.cloudresourcemanager.model.TestIamPermissionsRequest;
import com.google.api.services.cloudresourcemanager.model.TestIamPermissionsResponse;
import com.google.api.services.compute.Compute;
import com.google.api.services.compute.ComputeRequest;
import com.google.api.services.compute.model.Address;
import com.google.api.services.compute.model.AllocationSpecificSKUReservation;
import com.google.api.services.compute.model.AttachedDisk;
import com.google.api.services.compute.model.BackendService;
import com.google.api.services.compute.model.Disk;
import com.google.api.services.compute.model.Firewall;
import com.google.api.services.compute.model.FirewallList;
import com.google.api.services.compute.model.FirewallPolicy;
import com.google.api.services.compute.model.ForwardingRule;
import com.google.api.services.compute.model.ForwardingRuleList;
import com.google.api.services.compute.model.HTTPHealthCheck;
import com.google.api.services.compute.model.HealthCheck;
import com.google.api.services.compute.model.Instance;
import com.google.api.services.compute.model.InstanceGroup;
import com.google.api.services.compute.model.InstanceGroupsAddInstancesRequest;
import com.google.api.services.compute.model.InstanceGroupsListInstances;
import com.google.api.services.compute.model.InstanceGroupsListInstancesRequest;
import com.google.api.services.compute.model.InstanceGroupsRemoveInstancesRequest;
import com.google.api.services.compute.model.InstanceList;
import com.google.api.services.compute.model.InstanceReference;
import com.google.api.services.compute.model.InstanceTemplate;
import com.google.api.services.compute.model.InstanceTemplateList;
import com.google.api.services.compute.model.InstanceWithNamedPorts;
import com.google.api.services.compute.model.Network;
import com.google.api.services.compute.model.NetworkList;
import com.google.api.services.compute.model.Operation;
import com.google.api.services.compute.model.OperationList;
import com.google.api.services.compute.model.RegionSetLabelsRequest;
import com.google.api.services.compute.model.Reservation;
import com.google.api.services.compute.model.ReservationAggregatedList;
import com.google.api.services.compute.model.ReservationList;
import com.google.api.services.compute.model.ReservationsScopedList;
import com.google.api.services.compute.model.RouteList;
import com.google.api.services.compute.model.Router;
import com.google.api.services.compute.model.RouterAggregatedList;
import com.google.api.services.compute.model.RoutersScopedList;
import com.google.api.services.compute.model.Subnetwork;
import com.google.api.services.compute.model.SubnetworkList;
import com.google.api.services.compute.model.TCPHealthCheck;
import com.google.auth.http.HttpCredentialsAdapter;
import com.google.auth.oauth2.ComputeEngineCredentials;
import com.google.auth.oauth2.GoogleCredentials;
import com.google.cloud.kms.v1.CryptoKey;
import com.google.cloud.kms.v1.KeyManagementServiceClient;
import com.google.cloud.kms.v1.KeyManagementServiceSettings;
import com.yugabyte.yw.cloud.CloudAPI;
import com.yugabyte.yw.common.CloudUtil.Protocol;
import com.yugabyte.yw.common.GCPUtil;
import com.yugabyte.yw.common.PlatformServiceException;
import com.yugabyte.yw.common.Util;
import com.yugabyte.yw.common.config.GlobalConfKeys;
import com.yugabyte.yw.common.config.ProviderConfKeys;
import com.yugabyte.yw.common.config.RuntimeConfGetter;
import com.yugabyte.yw.models.Provider;
import com.yugabyte.yw.models.helpers.CloudInfoInterface;
import com.yugabyte.yw.models.helpers.provider.GCPCloudInfo;
import java.io.ByteArrayInputStream;
import java.io.IOException;
import java.net.URI;
import java.security.GeneralSecurityException;
import java.time.Duration;
import java.time.Instant;
import java.time.OffsetDateTime;
import java.time.format.DateTimeParseException;
import java.util.ArrayList;
import java.util.HashMap;
import java.util.List;
import java.util.Map;
import java.util.Optional;
import java.util.regex.Pattern;
import java.util.stream.Collectors;
import lombok.Value;
import lombok.extern.slf4j.Slf4j;
import org.apache.commons.collections4.CollectionUtils;
import org.apache.commons.lang3.StringUtils;
import play.libs.Json;

@Slf4j
public class GCPProjectApiClient {

  // The GC deletes only reservations that match these patterns. Changing the name prefix or the tag
  // makes it skip the reservations created before the change.
  public static final String RESERVATION_NAME_PREFIX = "r-";
  public static final String RESERVATION_UNIVERSE_UUID_TAG = "universe-uuid";

  private static final Pattern YBA_RESERVATION_NAME_PATTERN =
      Pattern.compile(RESERVATION_NAME_PREFIX + Util.PATTERN_FOR_UUID);
  private static final Pattern YBA_RESERVATION_DESCRIPTION_PATTERN =
      Pattern.compile(
          "^" + RESERVATION_UNIVERSE_UUID_TAG + "=" + Util.PATTERN_FOR_UUID + "$",
          Pattern.MULTILINE);

  private Compute compute;
  private String project;
  private RuntimeConfGetter runtimeConfGetter;
  OperationPoller operationPoller;
  private Provider provider;
  private GoogleCredentials credentials;
  private HttpRequestInitializer requestInitializer;
  private HttpTransport httpTransport;

  public class OperationPoller {
    /**
     * Utility method to make execution blocking until GCP completes resource creation operations We
     * poll the operation object to check if the operation has completed or not
     *
     * @param operation the operation that we are waiting to get completed
     * @return the error, if any, else {@code null} if there was no error
     */
    public void waitForOperationCompletion(Operation operation) {
      Duration pollingInterval =
          runtimeConfGetter.getConfForScope(
              provider, ProviderConfKeys.operationStatusPollingInterval);
      Duration timeoutInterval =
          runtimeConfGetter.getConfForScope(provider, ProviderConfKeys.operationTimeoutInterval);
      long start = System.currentTimeMillis();
      String zone = CloudAPI.getResourceNameFromResourceUrl(operation.getZone());
      String region = CloudAPI.getResourceNameFromResourceUrl(operation.getRegion());
      String status = operation.getStatus();
      String opId = operation.getName();
      try {
        while (operation != null && !status.equals("DONE")) {
          Thread.sleep(pollingInterval.toMillis());
          log.info("Waiting for operation to complete: " + operation.getName());
          if (zone != null) {
            Compute.ZoneOperations.Get get = compute.zoneOperations().get(project, zone, opId);
            operation = get.execute();
          } else if (region != null) {
            Compute.RegionOperations.Get get =
                compute.regionOperations().get(project, region, opId);
            operation = get.execute();
          } else {
            Compute.GlobalOperations.Get get = compute.globalOperations().get(project, opId);
            operation = get.execute();
          }
          if (operation != null) {
            status = operation.getStatus();
          }
          if (!status.equals("DONE")
              && System.currentTimeMillis() - start >= timeoutInterval.toMillis()) {
            throw new InterruptedException("Timed out waiting for operation to complete");
          }
        }
      } catch (InterruptedException e) {
        throw new PlatformServiceException(
            INTERNAL_SERVER_ERROR,
            "Timed out waiting for operation to complete: " + operation.getKind());
      } catch (IOException e) {
        throw new PlatformServiceException(INTERNAL_SERVER_ERROR, "Failed to connect to GCP.");
      }
      if (operation != null && operation.getError() != null) {
        throw new PlatformServiceException(
            INTERNAL_SERVER_ERROR, operation.getError().getErrors().toString());
      }
    }
  }

  public GCPProjectApiClient(RuntimeConfGetter runtimeConfGetter, Provider provider) {
    this.provider = provider;
    this.runtimeConfGetter = runtimeConfGetter;
    GCPCloudInfo cloudInfo = CloudInfoInterface.get(provider);
    try {
      compute = buildComputeClient(cloudInfo);
    } catch (GeneralSecurityException | IOException e) {
      log.error("Error in building GCP client", e);
      throw new PlatformServiceException(
          INTERNAL_SERVER_ERROR, "Failed to initialilze GCP service.");
    }
    project = cloudInfo.getGceProject();
    this.operationPoller = new OperationPoller();
  }

  /**
   * Get details about an Instance Group within a zone from its name
   *
   * @param zone Zone in which the instance group resides
   * @param instanceGroupName Name of the instance group
   * @return InstanceGroup object with details about the instance group
   */
  public InstanceGroup getInstanceGroup(String zone, String instanceGroupName) {
    InstanceGroup instanceGroup = getInstanceGroupIfExists(zone, instanceGroupName);
    if (instanceGroup == null) {
      throw new PlatformServiceException(
          BAD_REQUEST, "Failed to find instance group with name " + instanceGroupName);
    }
    return instanceGroup;
  }

  /**
   * Checks whether an instance template exists. Uses list rather than get so that it needs only
   * compute.instanceTemplates.list, which every provider that passes a template to
   * instances().insert() already has.
   *
   * @param instanceTemplateName Name of the global instance template
   */
  public boolean checkInstanceTemplateExists(String instanceTemplateName) {
    try {
      String filter = "name eq " + instanceTemplateName;
      InstanceTemplateList instanceTemplateList =
          compute.instanceTemplates().list(project).setFilter(filter).execute();
      return instanceTemplateList.getItems() != null;
    } catch (Exception e) {
      log.error("Error in retrieving instance template", e);
      throw new PlatformServiceException(
          BAD_REQUEST, "Error in retrieving instance template [check logs for more info]");
    }
  }

  /**
   * Fetches an instance template by name. Needs compute.instanceTemplates.get, which is only
   * required when {@code yb.gcp.read_instance_template} is on.
   *
   * @param instanceTemplateName Name of the global instance template
   * @return the template, or {@code null} if no template by that name exists in the project
   */
  public InstanceTemplate getInstanceTemplate(String instanceTemplateName) {
    try {
      return compute.instanceTemplates().get(project, instanceTemplateName).execute();
    } catch (GoogleJsonResponseException e) {
      if (e.getStatusCode() == NOT_FOUND) {
        return null;
      }
      log.error("Error in retrieving instance template", e);
      if (e.getStatusCode() == FORBIDDEN) {
        throw new PlatformServiceException(
            BAD_REQUEST,
            String.format(
                "The SA does not have compute.instanceTemplates.get on instance template %s. Grant"
                    + " that permission, or turn off yb.gcp.read_instance_template.",
                instanceTemplateName));
      }
      throw new PlatformServiceException(
          BAD_REQUEST, "Error in retrieving instance template [check logs for more info]");
    } catch (Exception e) {
      log.error("Error in retrieving instance template", e);
      throw new PlatformServiceException(
          BAD_REQUEST, "Error in retrieving instance template [check logs for more info]");
    }
  }

  /** The CMEK keys an instance template declares, split by the disk role they apply to. */
  @Value
  public static class TemplateDiskKmsKeys {
    String bootDiskKey;
    String dataDiskKey;
  }

  /**
   * Returns the CMEK keys declared on an instance template's boot and data disks. The data disks
   * YBA creates are identical, so the first data disk key in the template applies to all of them.
   */
  public static TemplateDiskKmsKeys getTemplateDiskKmsKeys(InstanceTemplate instanceTemplate) {
    if (instanceTemplate == null
        || instanceTemplate.getProperties() == null
        || instanceTemplate.getProperties().getDisks() == null) {
      return new TemplateDiskKmsKeys(null, null);
    }
    String bootDiskKey = null;
    String dataDiskKey = null;
    for (AttachedDisk disk : instanceTemplate.getProperties().getDisks()) {
      if (disk.getDiskEncryptionKey() == null
          || StringUtils.isEmpty(disk.getDiskEncryptionKey().getKmsKeyName())) {
        continue;
      }
      String diskKey = disk.getDiskEncryptionKey().getKmsKeyName();
      if (Boolean.TRUE.equals(disk.getBoot())) {
        bootDiskKey = diskKey;
      } else if (dataDiskKey == null) {
        dataDiskKey = diskKey;
      }
    }
    if (bootDiskKey != null || dataDiskKey != null) {
      log.info(
          "Instance template {} CMEK keys: boot disk {}, data disks {}",
          instanceTemplate.getName(),
          bootDiskKey,
          dataDiskKey);
    }
    return new TemplateDiskKmsKeys(bootDiskKey, dataDiskKey);
  }

  public void checkInstanceFetching() throws IOException, GeneralSecurityException {
    compute.instances().aggregatedList(project).setMaxResults(1L).execute();
  }

  /**
   * Get details about a regionalBackendService from its name
   *
   * @param region Region in which the backend service was created
   * @param backendServiceName Name of the backend service
   * @return BackendService object, containing details about the backend service
   */
  public BackendService getBackendService(String region, String backendServiceName) {
    BackendService backendService = getRegionalBackendServiceIfExists(region, backendServiceName);
    if (backendService == null) {
      throw new PlatformServiceException(
          BAD_REQUEST,
          "Cannot find backed service (Load balancer) with given name " + backendServiceName);
    }
    return backendService;
  }

  /**
   * Remove the list of instances from the instance group Note that this method does not delete the
   * instances themselves. It just removes the instances form the instance group It also does not
   * delete the instance group if it becomes empty after removing the instances
   *
   * @param zone Zone for the instance group
   * @param instanceGroupName Name of the instance group
   * @param instances List of instance references that need to be removed from the instance group
   * @throws IOException when connection to GCP fails
   */
  public void removeInstancesFromInstaceGroup(
      String zone, String instanceGroupName, List<InstanceReference> instances) throws IOException {
    if (instances != null && !CollectionUtils.isEmpty(instances)) {
      InstanceGroupsRemoveInstancesRequest request = new InstanceGroupsRemoveInstancesRequest();
      request.setInstances(instances);
      log.debug("Removing instances " + instances + "from instance group " + instanceGroupName);
      Operation response =
          compute
              .instanceGroups()
              .removeInstances(project, zone, instanceGroupName, request)
              .execute();
      operationPoller.waitForOperationCompletion(response);
      log.info("Sucessfully removed instances from instance group " + instanceGroupName);
    }
  }

  /**
   * Add the given list of instances to the instance group The instances must be present in the same
   * zone as that of the instance group
   *
   * @param zone Zone in which the instance group and instances are present
   * @param instanceGroupName Name of the instance group
   * @param instances List of instance references for the instances that need to be added to the
   *     instance group
   * @throws IOException when connection to GCP fails
   */
  public void addInstancesToInstaceGroup(
      String zone, String instanceGroupName, List<InstanceReference> instances) throws IOException {
    if (instances != null && !CollectionUtils.isEmpty(instances)) {
      InstanceGroupsAddInstancesRequest request = new InstanceGroupsAddInstancesRequest();
      request.setInstances(instances);
      log.debug("Adding instances " + instances + "to instance group " + instanceGroupName);
      Operation response =
          compute
              .instanceGroups()
              .addInstances(project, zone, instanceGroupName, request)
              .execute();
      operationPoller.waitForOperationCompletion(response);
      log.info("Sucessfully added instances to instance group: " + instanceGroupName);
    }
  }

  /**
   * Creates a new regional TCP health check on the specified port, with default parameters
   *
   * @param region Region for which the health check needs to be created
   * @param healthCheckName Name of the health check
   * @param port Port at which the health check will probe to check for the health of the VM
   * @return URL for the newly created health check
   */
  public String createNewTCPHealthCheckForPort(
      String region, String healthCheckName, Integer port) {
    HealthCheck healthCheck =
        new HealthCheck()
            .setName(healthCheckName)
            .setType(Protocol.TCP.name())
            .setTcpHealthCheck(new TCPHealthCheck().setPort(port));
    return executeAndWait(
        "create health check " + healthCheckName,
        () -> compute.regionHealthChecks().insert(project, region, healthCheck));
  }

  /**
   * Creates a new regional HTTP health check on the specified port, with default parameters
   *
   * @param region Region for which the health check needs to be created
   * @param healthCheckName Name of the health check
   * @param port Port at which the health check will probe to check for the health of the VM
   * @param requestPath Path at which the health check will probe to check status
   * @return URL for the newly created health check
   */
  public String createNewHTTPHealthCheckForPort(
      String region, String healthCheckName, Integer port, String requestPath) {
    HealthCheck healthCheck =
        new HealthCheck()
            .setName(healthCheckName)
            .setType(Protocol.HTTP.name())
            .setHttpHealthCheck(new HTTPHealthCheck().setPort(port).setRequestPath(requestPath));
    return executeAndWait(
        "create health check " + healthCheckName,
        () -> compute.regionHealthChecks().insert(project, region, healthCheck));
  }

  public String updateHealthCheck(String region, HealthCheck healthCheck) {
    String healthCheckName = healthCheck.getName();
    return executeAndWait(
        "update health check " + healthCheckName,
        () -> compute.regionHealthChecks().update(project, region, healthCheckName, healthCheck));
  }

  /**
   * Get details about a regional health check from its name
   *
   * @param region Region in which the health check lives
   * @param healthCheckName Name of the health check
   * @return HelathCheck object containing the details of the health check
   */
  public HealthCheck getRegionalHelathCheckByName(String region, String healthCheckName) {
    HealthCheck healthCheck = getRegionalHealthCheckIfExists(region, healthCheckName);
    if (healthCheck == null) {
      throw new PlatformServiceException(
          BAD_REQUEST, "Failed to fetch health check for name: " + healthCheckName);
    }
    return healthCheck;
  }

  /**
   * Compute client with the identity of the YBA host: the service account of its VM. For lookups in
   * a request, so each HTTP call has 20-second connect and read timeouts.
   */
  public static Compute buildHostComputeClient() {
    HttpCredentialsAdapter credentials =
        new HttpCredentialsAdapter(ComputeEngineCredentials.create());
    HttpRequestInitializer initializer =
        request -> {
          credentials.initialize(request);
          request.setConnectTimeout(20_000);
          request.setReadTimeout(20_000);
        };
    return new Compute.Builder(
            new NetHttpTransport(), GsonFactory.getDefaultInstance(), initializer)
        .setApplicationName("")
        .build();
  }

  public Compute buildComputeClient(GCPCloudInfo cloudInfo)
      throws GeneralSecurityException, IOException {
    boolean useHostCredentials =
        Optional.ofNullable(cloudInfo.getUseHostCredentials()).orElse(false);
    if (useHostCredentials) {
      log.info("using host's service account credentials for provisioning the provider");
      credentials = ComputeEngineCredentials.create();
    } else {
      ObjectMapper mapper = Json.mapper();
      JsonNode gceCreds = mapper.readTree(cloudInfo.getGceApplicationCredentials());
      credentials =
          GoogleCredentials.fromStream(
              new ByteArrayInputStream(mapper.writeValueAsBytes(gceCreds)));
    }
    requestInitializer = getHttpRequestInitializerWithBackoff();
    // Not GoogleNetHttpTransport.newTrustedTransport(): its bundled google.p12 can't be read in
    // FIPS mode. This uses the JVM default trust store.
    httpTransport = new NetHttpTransport();
    // Create Compute Engine object.
    return new Compute.Builder(httpTransport, GsonFactory.getDefaultInstance(), requestInitializer)
        .setApplicationName("")
        .build();
  }

  /**
   * Build a custom HttpRequestInitializer which retries Http requests on 5xx server errors via a
   * handler. Rest of the logic is same as original library code here :
   * https://github.com/googleapis/google-auth-library-java/blob/
   * d42f30acae7c7bd81afbecbfa83ebde5c6db931a/oauth2_http/java/com/
   * google/auth/http/HttpCredentialsAdapter.java#L85
   */
  private HttpRequestInitializer getHttpRequestInitializerWithBackoff() {
    return new HttpRequestInitializer() {
      @Override
      public void initialize(HttpRequest request) throws IOException {
        HttpBackOffUnsuccessfulResponseHandler handler =
            new HttpBackOffUnsuccessfulResponseHandler(new ExponentialBackOff());
        request.setUnsuccessfulResponseHandler(handler);

        if (!credentials.hasRequestMetadata()) {
          return;
        }
        HttpHeaders requestHeaders = request.getHeaders();
        URI uri = null;
        if (request.getUrl() != null) {
          uri = request.getUrl().toURI();
        }
        Map<String, List<String>> credentialHeaders = credentials.getRequestMetadata(uri);
        if (credentialHeaders == null) {
          return;
        }
        for (Map.Entry<String, List<String>> entry : credentialHeaders.entrySet()) {
          String headerName = entry.getKey();
          List<String> requestValues = new ArrayList<>();
          requestValues.addAll(entry.getValue());
          requestHeaders.put(headerName, requestValues);
        }
      }
    };
  }

  /**
   * Create a new instnce group An instance group can only hold instances that are in the same zone
   * as that of the instance group
   *
   * @param zone Zone for which the instance group needs to be created
   * @param instanceGroupName Name of the instance group
   * @return URL of the newly created instance group
   * @throws IOException when connection to GCP fails
   */
  public String createNewInstanceGroupInZone(String zone, String instanceGroupName)
      throws IOException {
    InstanceGroup instanceGroup = new InstanceGroup();
    instanceGroup.setName(instanceGroupName);
    log.info("About to create new instance group " + instanceGroupName);
    Operation response = compute.instanceGroups().insert(project, zone, instanceGroup).execute();
    operationPoller.waitForOperationCompletion(response);
    log.info("New instance group created with name: " + instanceGroupName);
    return response.getTargetLink();
  }

  /**
   * Get a list of all the regional forwarding rules that have one of the backend as the given
   * backend
   *
   * @param region Region for which the forwarding rules are needed
   * @param backendUrl Url of the backend
   * @return List of ForwardingRule objects
   */
  public List<ForwardingRule> getRegionalForwardingRulesForBackend(
      String region, String backendUrl) {
    List<ForwardingRule> forwardingRules = new ArrayList();
    try {
      Compute.ForwardingRules.List request = compute.forwardingRules().list(project, region);
      request.setFilter("backendService:\"" + backendUrl + "\"");
      ForwardingRuleList response;
      do {
        response = request.execute();
        if (response.getItems() == null) {
          continue;
        }
        for (ForwardingRule forwardingRule : response.getItems()) {
          forwardingRules.add(forwardingRule);
        }
        request.setPageToken(response.getNextPageToken());
      } while (response.getNextPageToken() != null);
      log.info("Sucessfully fetched all forwarding rules");
      return forwardingRules;
    } catch (GoogleJsonResponseException e) {
      log.error("Failed to fetch forwarding rules for region {}", region, e);
      throw new PlatformServiceException(
          BAD_REQUEST, "Failed to fetch forwarding rules for region: " + region);
    } catch (IOException e) {
      log.error("Failed to fetch forwarding rules for region {}", region, e);
      throw new PlatformServiceException(
          INTERNAL_SERVER_ERROR, "Failed to fetch forwarding rules for backend " + backendUrl);
    }
  }

  /**
   * Get details for all nodes in a zone froom their names
   *
   * @param zone Zone in which the instance was created
   * @param nodeNames List of names of all instances in the zone, for which details are required
   * @return List of InstanceReference objects, each containing details about one instance
   */
  public List<InstanceReference> getInstancesInZoneByNames(String zone, List<String> nodeNames) {
    List<InstanceReference> instances = new ArrayList<>();
    if (nodeNames.isEmpty()) {
      return instances;
    }
    try {
      String fillterString =
          "name: \"" + nodeNames.stream().collect(Collectors.joining("\" OR name: \"")) + "\"";
      Compute.Instances.List request = compute.instances().list(project, zone);
      request.setFilter(fillterString);
      InstanceList response;
      log.debug("Starting to fetch instance lists for Availablity zone: " + zone);
      do {
        response = request.execute();
        if (response.getItems() == null) {
          continue;
        }
        for (Instance instance : response.getItems()) {
          instances.add((new InstanceReference()).setInstance(instance.getSelfLink()));
        }
      } while (response.getNextPageToken() != null);
    } catch (GoogleJsonResponseException e) {
      log.error("Failed to fetch instances in zone {}", zone, e);
      throw new PlatformServiceException(BAD_REQUEST, "Failed to fetch instances in zone: " + zone);
    } catch (IOException e) {
      log.error("Failed to fetch instances in zone {}", zone, e);
      throw new PlatformServiceException(INTERNAL_SERVER_ERROR, "Failed to connect to GCP.");
    }
    if (instances.size() != nodeNames.size()) {
      throw new PlatformServiceException(
          INTERNAL_SERVER_ERROR, "Could not find details for all nodes in zone: " + zone);
    }
    return instances;
  }

  /**
   * Get a list of all instances that are a part of the given instance group
   *
   * @param zone Zone in which the instance group belongs
   * @param instanceGroupName Name of the instance group
   * @return List of InstanceReference objects, each one containing details about one of the
   *     instacne that is a part of the group
   */
  public List<InstanceReference> getInstancesForInstanceGroup(
      String zone, String instanceGroupName) {
    List<InstanceReference> instances = new ArrayList<>();
    if (instanceGroupName == null || zone == null) {
      return instances;
    }
    InstanceGroupsListInstancesRequest requestBody = new InstanceGroupsListInstancesRequest();
    try {
      Compute.InstanceGroups.ListInstances request =
          compute.instanceGroups().listInstances(project, zone, instanceGroupName, requestBody);
      InstanceGroupsListInstances response;
      do {
        response = request.execute();
        if (response.getItems() == null) {
          continue;
        }
        for (InstanceWithNamedPorts instanceWithNamedPorts : response.getItems()) {
          instances.add(
              (new InstanceReference()).setInstance(instanceWithNamedPorts.getInstance()));
        }
        request.setPageToken(response.getNextPageToken());
      } while (response.getNextPageToken() != null);
      log.info("Sucessfully fetched instances for instance group " + instanceGroupName);
    } catch (GoogleJsonResponseException e) {
      log.error("Failed to fetch instances for instance group " + instanceGroupName, e);
      throw new PlatformServiceException(
          BAD_REQUEST, "Failed to fetch instances for instance group: " + instanceGroupName);
    } catch (IOException e) {
      log.error("Failed to fetch instances for instance group " + instanceGroupName, e);
      throw new PlatformServiceException(
          INTERNAL_SERVER_ERROR, "Error in getting instances for group " + instanceGroupName);
    }
    return instances;
  }

  /**
   * Update details about an existing regional backend service
   *
   * @param region Region in which the backend service was orignally created
   * @param backendService Updated Backend Service object that needs to be written
   * @throws IOException when connection to GCP fails
   */
  public void updateBackendService(String region, BackendService backendService)
      throws IOException {
    String backendServiceUrl = backendService.getSelfLink();
    String backendServiceName = CloudAPI.getResourceNameFromResourceUrl(backendServiceUrl);
    Operation response =
        compute
            .regionBackendServices()
            .update(project, region, backendServiceName, backendService)
            .execute();
    operationPoller.waitForOperationCompletion(response);
  }

  // Not found: get returns null, delete is a no-op.

  @FunctionalInterface
  private interface ComputeCall<T> {
    ComputeRequest<T> build() throws IOException;
  }

  public HealthCheck getRegionalHealthCheckIfExists(String region, String name) {
    return getIfExists(
        "health check " + name, () -> compute.regionHealthChecks().get(project, region, name));
  }

  public void deleteRegionalHealthCheck(String region, String name) {
    deleteIfExists(
        "health check " + name, () -> compute.regionHealthChecks().delete(project, region, name));
  }

  public BackendService getRegionalBackendServiceIfExists(String region, String name) {
    return getIfExists(
        "backend service " + name,
        () -> compute.regionBackendServices().get(project, region, name));
  }

  public String createInternalBackendService(
      String region, String name, String networkUrl, String healthCheckUrl) {
    BackendService backendService =
        new BackendService()
            .setName(name)
            .setLoadBalancingScheme("INTERNAL")
            .setProtocol(Protocol.TCP.name())
            .setNetwork(networkUrl)
            .setHealthChecks(List.of(healthCheckUrl));
    return executeAndWait(
        "create backend service " + name,
        () -> compute.regionBackendServices().insert(project, region, backendService));
  }

  public void deleteRegionalBackendService(String region, String name) {
    deleteIfExists(
        "backend service " + name,
        () -> compute.regionBackendServices().delete(project, region, name));
  }

  public Address getRegionalAddressIfExists(String region, String name) {
    return getIfExists("address " + name, () -> compute.addresses().get(project, region, name));
  }

  // Re-reads the address: the insert operation does not carry the IP that GCP chose.
  public Address createInternalAddress(String region, String name, String subnetworkUrl) {
    Address address =
        new Address().setName(name).setAddressType("INTERNAL").setSubnetwork(subnetworkUrl);
    executeAndWait(
        "create address " + name, () -> compute.addresses().insert(project, region, address));
    return getRegionalAddressIfExists(region, name);
  }

  public void deleteRegionalAddress(String region, String name) {
    deleteIfExists("address " + name, () -> compute.addresses().delete(project, region, name));
  }

  public ForwardingRule getRegionalForwardingRuleIfExists(String region, String name) {
    return getIfExists(
        "forwarding rule " + name, () -> compute.forwardingRules().get(project, region, name));
  }

  public ForwardingRule createInternalForwardingRule(
      String region,
      String name,
      String backendServiceUrl,
      String addressUrl,
      String networkUrl,
      String subnetworkUrl,
      List<Integer> ports) {
    ForwardingRule rule =
        new ForwardingRule()
            .setName(name)
            .setLoadBalancingScheme("INTERNAL")
            .setIPProtocol(Protocol.TCP.name())
            .setPorts(ports.stream().map(String::valueOf).collect(Collectors.toList()))
            .setBackendService(backendServiceUrl)
            .setIPAddress(addressUrl)
            .setNetwork(networkUrl)
            .setSubnetwork(subnetworkUrl)
            .setAllowGlobalAccess(true);
    executeAndWait(
        "create forwarding rule " + name,
        () -> compute.forwardingRules().insert(project, region, rule));
    // Re-read for the label fingerprint.
    return getRegionalForwardingRuleIfExists(region, name);
  }

  public void deleteRegionalForwardingRule(String region, String name) {
    deleteIfExists(
        "forwarding rule " + name, () -> compute.forwardingRules().delete(project, region, name));
  }

  public InstanceGroup getInstanceGroupIfExists(String zone, String name) {
    return getIfExists(
        "instance group " + name, () -> compute.instanceGroups().get(project, zone, name));
  }

  public void deleteInstanceGroup(String zone, String name) {
    deleteIfExists(
        "instance group " + name, () -> compute.instanceGroups().delete(project, zone, name));
  }

  /** The fingerprint must come from the current resource. */
  public void setAddressLabels(
      String region, String name, String labelFingerprint, Map<String, String> labels) {
    RegionSetLabelsRequest request =
        new RegionSetLabelsRequest().setLabelFingerprint(labelFingerprint).setLabels(labels);
    executeAndWait(
        "set the labels of address " + name,
        () -> compute.addresses().setLabels(project, region, name, request));
  }

  public void setForwardingRuleLabels(
      String region, String name, String labelFingerprint, Map<String, String> labels) {
    RegionSetLabelsRequest request =
        new RegionSetLabelsRequest().setLabelFingerprint(labelFingerprint).setLabels(labels);
    executeAndWait(
        "set the labels of forwarding rule " + name,
        () -> compute.forwardingRules().setLabels(project, region, name, request));
  }

  private <T> T getIfExists(String what, ComputeCall<T> call) {
    try {
      return call.build().execute();
    } catch (IOException e) {
      if (isNotFound(e)) {
        return null;
      }
      throw toPlatformException("get " + what, e);
    }
  }

  // Returns the URL of the resource that the operation created or changed.
  private String executeAndWait(String what, ComputeCall<Operation> call) {
    Operation operation;
    try {
      operation = call.build().execute();
    } catch (IOException e) {
      throw toPlatformException(what, e);
    }
    operationPoller.waitForOperationCompletion(operation);
    log.info("Finished: {}", what);
    return operation.getTargetLink();
  }

  private void deleteIfExists(String what, ComputeCall<Operation> call) {
    try {
      operationPoller.waitForOperationCompletion(call.build().execute());
      log.info("Deleted {}", what);
    } catch (IOException e) {
      if (isNotFound(e)) {
        log.info("{} does not exist", StringUtils.capitalize(what));
        return;
      }
      throw toPlatformException("delete " + what, e);
    }
  }

  private static boolean isNotFound(IOException e) {
    return e instanceof GoogleJsonResponseException
        && ((GoogleJsonResponseException) e).getStatusCode() == NOT_FOUND;
  }

  private static PlatformServiceException toPlatformException(String what, IOException e) {
    log.error("Failed to " + what, e);
    if (e instanceof GoogleJsonResponseException) {
      GoogleJsonError details = ((GoogleJsonResponseException) e).getDetails();
      String message =
          details != null && details.getMessage() != null ? details.getMessage() : e.getMessage();
      return new PlatformServiceException(BAD_REQUEST, "Failed to " + what + ": " + message);
    }
    return new PlatformServiceException(
        INTERNAL_SERVER_ERROR, "Failed to " + what + ": " + e.getMessage());
  }

  public List<String> checkTagsExistence(
      List<String> firewallTagsList, String vpcNetwork, String vpcProject) {
    try {
      String networkSelfLink = String.format(GCPUtil.NETWORK_SELFLINK, vpcProject, vpcNetwork);
      String pageToken = null;
      String filter = "(network eq " + networkSelfLink + ")(disabled eq false)";
      Compute.Firewalls.List listFirewallsRequest = compute.firewalls().list(vpcProject);
      listFirewallsRequest.setFilter(filter);
      do {
        if (pageToken != null) {
          listFirewallsRequest.setPageToken(pageToken);
        }
        FirewallList firewallList = listFirewallsRequest.execute();
        if (firewallList.getItems() != null) {
          // Filter out rules with null target tags
          List<String> allTags =
              firewallList.getItems().stream()
                  .filter(rule -> rule.getTargetTags() != null)
                  .flatMap(
                      rule -> rule.getTargetTags().stream()) // Flatten target tags from all rules
                  .distinct() // Remove duplicates
                  .collect(Collectors.toList());
          firewallTagsList.removeAll(allTags); // Clear the list
        }
        pageToken = firewallList.getNextPageToken();
      } while (!firewallTagsList.isEmpty() && pageToken != null);
      log.info("Sucessfully fetched all firewall rules");

      return firewallTagsList;
    } catch (Exception e) {
      log.error("Error in retrieving tags", e);
      String errorMsg = "Error in retrieving tags [check logs for more info]";
      throw new PlatformServiceException(BAD_REQUEST, errorMsg);
    }
  }

  public boolean checkVpcExistence(String vpcProject, String vpcNetwork) {
    try {
      String filter = "name eq " + vpcNetwork;
      NetworkList network = compute.networks().list(vpcProject).setFilter(filter).execute();
      return network.getItems() != null;
    } catch (Exception e) {
      log.error("Error in retrieving vpc", e);
      String errorMsg = "Error in retrieving vpc [check logs for more info]";
      throw new PlatformServiceException(BAD_REQUEST, errorMsg);
    }
  }

  private CloudResourceManager buildCloudResourceManagerClient() {
    return new CloudResourceManager.Builder(
            httpTransport, GsonFactory.getDefaultInstance(), requestInitializer)
        .setApplicationName("")
        .build();
  }

  private KeyManagementServiceClient buildKmsClient() throws IOException {
    return KeyManagementServiceClient.create(
        KeyManagementServiceSettings.newBuilder()
            .setCredentialsProvider(FixedCredentialsProvider.create(credentials))
            .build());
  }

  /**
   * Fetches a Cloud KMS crypto key. Any {@code cryptoKeyVersions} suffix on the name is stripped
   * first, since Compute returns fully-versioned key names but the KMS API expects the key itself.
   *
   * @throws com.google.api.gax.rpc.ApiException if the key is missing or inaccessible
   */
  public CryptoKey getCryptoKey(String kmsKeyName) {
    try (KeyManagementServiceClient kmsClient = buildKmsClient()) {
      return kmsClient.getCryptoKey(stripCryptoKeyVersion(kmsKeyName));
    } catch (IOException e) {
      log.error("Error in building the Cloud KMS client", e);
      throw new PlatformServiceException(
          INTERNAL_SERVER_ERROR, "Failed to connect to Cloud KMS [check logs for more info]");
    }
  }

  private static String stripCryptoKeyVersion(String kmsKeyName) {
    int versionIndex = kmsKeyName.indexOf("/cryptoKeyVersions/");
    return versionIndex < 0 ? kmsKeyName : kmsKeyName.substring(0, versionIndex);
  }

  public List<String> testIam(List<String> reqPermissions) {
    try {
      CloudResourceManager crmService = buildCloudResourceManagerClient();

      TestIamPermissionsRequest request =
          new TestIamPermissionsRequest().setPermissions(reqPermissions);
      TestIamPermissionsResponse response =
          crmService.projects().testIamPermissions(project, request).execute();
      // Returns the list of granted permissions from the list of requested permissions
      List<String> grantedPermissions = response.getPermissions();
      if (grantedPermissions != null && !grantedPermissions.isEmpty()) {
        List<String> missingPermissions =
            reqPermissions.stream()
                .filter(p -> !grantedPermissions.contains(p))
                .collect(Collectors.toList());
        return missingPermissions;
      }
      return reqPermissions;
    } catch (Exception e) {
      log.error("Error in testing permissions", e);
      String errorMsg = "Error in testing permissions of the SA [check logs for more info]";
      throw new PlatformServiceException(BAD_REQUEST, errorMsg);
    }
  }

  public void checkImageExistence(String imageSelflink) {
    String imageName = imageSelflink.substring(imageSelflink.lastIndexOf("/") + 1);
    String imageProject = Util.extractRegexValue(imageSelflink, "projects/(.*?)/");
    try {
      // Validate existence in the specified image project
      compute.images().get(imageProject, imageName).execute();
    } catch (Exception e) {
      log.error("Error in retrieving images", e);
      String errorMsg = "Error in retrieving images [check logs for more info]";
      if (e instanceof GoogleJsonResponseException) {
        errorMsg =
            String.format("The resource image/%s is not found in the given GCP project", imageName);
      }
      throw new PlatformServiceException(BAD_REQUEST, errorMsg);
    }
  }

  public void validateSubnet(
      String regionCode, String subnet, String vpcNetwork, String vpcProject) {
    String errorMsg;
    try {
      String filter = "name eq " + subnet;
      SubnetworkList subnetworks =
          compute.subnetworks().list(vpcProject, regionCode).setFilter(filter).execute();
      if (subnetworks.getItems() == null) {
        errorMsg =
            String.format(
                "The resource subnet/%s is not found in the given GCP project/region", subnet);
        throw new PlatformServiceException(BAD_REQUEST, errorMsg);
      }

      // if subnet exists, check if it is associated to the VPC
      String networkUrl = subnetworks.getItems().get(0).get("network").toString();
      // ex: networkURL:
      // https://www.googleapis.com/compute/v1/projects/<p-name>/global/networks/<n-name>
      if (StringUtils.isEmpty(networkUrl)
          || !networkUrl.substring(networkUrl.lastIndexOf("/") + 1).equals(vpcNetwork)) {
        errorMsg = String.format("The subnet/%s is not associated with the given VPC", subnet);
        throw new PlatformServiceException(BAD_REQUEST, errorMsg);
      }
    } catch (PlatformServiceException e) {
      throw e;
    } catch (Exception e) {
      log.error("Error in retrieving subnets", e);
      errorMsg = "Error in retrieving subnets [check logs for more info]";
      throw new PlatformServiceException(BAD_REQUEST, errorMsg);
    }
  }

  /** The subnet, for its CIDR. Throws the SDK's exception, such as a 404 for a missing subnet. */
  public Subnetwork getSubnetwork(String vpcProject, String regionCode, String subnet)
      throws IOException {
    return compute.subnetworks().get(vpcProject, regionCode, subnet).execute();
  }

  /** The VPC network, for its peerings. Throws the SDK's exception. */
  public Network getNetwork(String vpcProject, String vpcNetwork) throws IOException {
    return compute.networks().get(vpcProject, vpcNetwork).execute();
  }

  /** The routes of the project that match {@code filter}, all pages. Throws the SDK's exception. */
  public List<com.google.api.services.compute.model.Route> getRoutes(
      String filter, String vpcProject) throws IOException {
    List<com.google.api.services.compute.model.Route> routes = new ArrayList<>();
    Compute.Routes.List request = compute.routes().list(vpcProject).setFilter(filter);
    RouteList response;
    do {
      response = request.execute();
      if (response.getItems() != null) {
        routes.addAll(response.getItems());
      }
      request.setPageToken(response.getNextPageToken());
    } while (response.getNextPageToken() != null);
    return routes;
  }

  /** The Cloud Routers of the project in every region, all pages. Throws the SDK's exception. */
  public List<Router> getRouters(String vpcProject) throws IOException {
    List<Router> routers = new ArrayList<>();
    Compute.Routers.AggregatedList request = compute.routers().aggregatedList(vpcProject);
    RouterAggregatedList response;
    do {
      response = request.execute();
      if (response.getItems() != null) {
        for (RoutersScopedList scoped : response.getItems().values()) {
          if (scoped.getRouters() != null) {
            routers.addAll(scoped.getRouters());
          }
        }
      }
      request.setPageToken(response.getNextPageToken());
    } while (response.getNextPageToken() != null);
    return routers;
  }

  public List<Firewall> getFirewallRules(String filter, String vpcProject) {
    List<Firewall> firewalls = new ArrayList<>();
    try {
      Compute.Firewalls.List request = compute.firewalls().list(vpcProject);

      // Optional: Add filter criteria if provided
      if (StringUtils.isNotEmpty(filter)) {
        request.setFilter(filter);
      }
      FirewallList response;
      do {
        response = request.execute();
        if (response.getItems() == null) {
          continue;
        }
        for (Firewall firewall : response.getItems()) {
          firewalls.add(firewall);
        }
        request.setPageToken(response.getNextPageToken());
      } while (response.getNextPageToken() != null);
      log.info("Sucessfully fetched all firewall rules");
      return firewalls;
    } catch (Exception e) {
      log.error("Error in retrieving firewall rules", e);
      String errorMsg = "Error in retrieving firewall rules [check logs for more info]";
      throw new PlatformServiceException(BAD_REQUEST, errorMsg);
    }
  }

  /*
   * FirewallPolicy object looks like:
   * {"kind": "compute#firewallPolicy",
   * "id": "651******077",
   * "creationTimestamp": "2024-02-14T23:14:58.536-08:00",
   * "name": "firewall-policy",
   * "description": "Created for GCP Provider Validation",
   * "rules": [
   *  {
   *    "kind": "compute#firewallPolicyRule",
   *    "description": "Exclude communication ....",
   *    "priority": 1000,
   *    "match": {
   *      "destIpRanges": [
   *        "10.0.0.0/8"
   *      ],
   *      "layer4Configs": [
   *        {
   *          "ipProtocol": "all"
   *        }
   *      ]},
   *    "action": "goto_next",
   *    "direction": "EGRESS",
   *    "enableLogging": false,
   *    "ruleTupleCount": 4
   *  }],
   * "fingerprint": "od7ks1hJI=",
   * "selfLink":
   * "https://www.googleapis.com/compute/v1/projects/yugabyte/global/firewallPolicies/policy",
   * "selfLinkWithId":
   * "https://www.googleapis.com/compute/v1/projects/yugabyte/global/firewallPolicies/651***648",
   * "associations": [
   *   {
   *     "name": "projects/yugabyte/global/networks/test",
   *     "attachmentTarget":
   * "https://www.googleapis.com/compute/v1/projects/yugabyte/global/networks/test"
   *   }],
   * "ruleTupleCount": 22}
   */
  public FirewallPolicy getNetworkFirewallPolicy(String vpcNetwork, String vpcProject) {
    FirewallPolicy policy = null;
    try {
      String filter = "name eq " + vpcNetwork;
      NetworkList network = compute.networks().list(vpcProject).setFilter(filter).execute();
      if (network.getItems() != null) {
        Object firewallPolicy = network.getItems().get(0).get("firewallPolicy");
        if (firewallPolicy != null) {
          String firewallPolicyName =
              firewallPolicy.toString().substring(firewallPolicy.toString().lastIndexOf("/") + 1);
          policy = compute.networkFirewallPolicies().get(vpcProject, firewallPolicyName).execute();
          return policy;
        }
      }
      return policy;
    } catch (Exception e) {
      log.error("Error in retrieving firewall policy", e);
      String errorMsg = "Error in retrieving firewall policy [check logs for more info]";
      throw new PlatformServiceException(BAD_REQUEST, errorMsg);
    }
  }

  public String getNetworkFirewallPolicyEnforcementOrder(String vpcProject, String vpcNetwork) {
    if (checkVpcExistence(vpcProject, vpcNetwork)) {
      try {
        Network network = compute.networks().get(vpcProject, vpcNetwork).execute();
        return network.getNetworkFirewallPolicyEnforcementOrder();
      } catch (Exception e) {
        log.error("Error in retrieving firewall policy enforcement order", e);
        String errorMsg =
            "Error in retrieving firewall policy enforcement order [check logs for more info]";
        throw new PlatformServiceException(BAD_REQUEST, errorMsg);
      }
    }
    return "";
  }

  /*
   * @param reservationName Name of the reservation
   * @param zone GCP zone (e.g., "us-central1-a")
   * @param instanceType Instance type (e.g., "n1-standard-4")
   * @param count Number of instances to reserve
   * @return The reservation name
   * @throws IOException when connection to GCP fails
   */
  public String createCapacityReservation(
      String reservationName, String zone, String instanceType, int count, Map<String, String> tags)
      throws IOException {

    if (fetchReservationIfExists(reservationName, zone) != null) {
      log.info(
          "Capacity reservation {} already exists in zone {}, skipping creation",
          reservationName,
          zone);
      return reservationName;
    }

    // Create the reservation object using the older API models
    com.google.api.services.compute.model.Reservation reservation =
        new com.google.api.services.compute.model.Reservation();
    reservation.setName(reservationName);

    // Set up specific reservation details
    com.google.api.services.compute.model.AllocationSpecificSKUReservation specificReservation =
        new com.google.api.services.compute.model.AllocationSpecificSKUReservation();
    specificReservation.setCount(Long.valueOf(count));

    com.google.api.services.compute.model.AllocationSpecificSKUAllocationReservedInstanceProperties
        instanceProperties =
            new com.google.api.services.compute.model
                .AllocationSpecificSKUAllocationReservedInstanceProperties();
    instanceProperties.setMachineType(instanceType);

    specificReservation.setInstanceProperties(instanceProperties);
    reservation.setSpecificReservation(specificReservation);

    // Set TTL for auto-deletion
    Duration ttl = runtimeConfGetter.getGlobalConf(GlobalConfKeys.gcpCapacityReservationTtl);
    Map<String, Object> deleteAfterDuration = new HashMap<>();
    deleteAfterDuration.put("seconds", String.valueOf(ttl.getSeconds()));
    reservation.set("deleteAfterDuration", deleteAfterDuration);

    if (tags != null && !tags.isEmpty()) {
      String description =
          tags.entrySet().stream()
              .map(e -> e.getKey() + "=" + e.getValue())
              .collect(Collectors.joining("\n"));
      reservation.setDescription(description);
    }

    log.debug("Creating capacity reservation: " + reservationName + " in zone: " + zone);
    Operation response = compute.reservations().insert(project, zone, reservation).execute();
    operationPoller.waitForOperationCompletion(response);
    log.info(
        "Successfully created capacity reservation: "
            + reservationName
            + " in zone: "
            + zone
            + " with "
            + count
            + " instances and TTL of "
            + ttl);

    return reservationName;
  }

  /**
   * Deletes a capacity reservation from a particular zone based on deleteOnlyIfFullyUtilized. A
   * reservation is fully utilized when inUseCount equals count.
   *
   * @param reservationName Name of the reservation to delete
   * @param zone GCP zone where the reservation exists
   * @param deleteOnlyIfFullyUtilized Whether to delete only if the reservation is fully utilized
   * @return true if reservation was deleted, false if not fully utilized
   * @throws IOException when connection to GCP fails
   */
  public boolean deleteCapacityReservation(
      String reservationName, String zone, boolean deleteOnlyIfFullyUtilized) throws IOException {
    log.debug(
        "Checking utilization of capacity reservation: " + reservationName + " in zone: " + zone);

    // Get the reservation to check utilization
    com.google.api.services.compute.model.Reservation reservation =
        compute.reservations().get(project, zone, reservationName).execute();

    if (reservation == null) {
      log.warn("Reservation not found: " + reservationName + " in zone: " + zone);
      return false;
    }

    com.google.api.services.compute.model.AllocationSpecificSKUReservation specificReservation =
        reservation.getSpecificReservation();

    Long count = specificReservation.getCount();
    Long inUseCount = specificReservation.getInUseCount();

    if (deleteOnlyIfFullyUtilized
        && (inUseCount == null || count == null || !inUseCount.equals(count))) {
      log.info(
          "Reservation "
              + reservationName
              + " is not fully utilized (inUseCount: "
              + inUseCount
              + ", count: "
              + count
              + "). Skipping deletion.");
      return false;
    }

    log.debug("Deleting capacity reservation: " + reservationName + " in zone: " + zone);
    Operation response = compute.reservations().delete(project, zone, reservationName).execute();
    operationPoller.waitForOperationCompletion(response);
    log.info("Successfully deleted capacity reservation: " + reservationName + " in zone: " + zone);
    return true;
  }

  /**
   * Lists all capacity reservations across all zones in the project. Uses aggregatedList to fetch
   * reservations from every zone in a single paginated call.
   *
   * @return Map from zone name (e.g., "us-central1-a") to list of Reservation objects in that zone
   * @throws IOException when connection to GCP fails
   */
  public Map<String, List<Reservation>> listAllCapacityReservations() throws IOException {
    Map<String, List<Reservation>> result = new HashMap<>();
    try {
      Compute.Reservations.AggregatedList request = compute.reservations().aggregatedList(project);
      ReservationAggregatedList response;
      do {
        response = request.execute();
        if (response.getItems() != null) {
          for (Map.Entry<String, ReservationsScopedList> entry : response.getItems().entrySet()) {
            ReservationsScopedList scopedList = entry.getValue();
            if (scopedList.getReservations() != null) {
              // Key is like "zones/us-central1-a", extract zone name
              String zone = CloudAPI.getResourceNameFromResourceUrl(entry.getKey());
              result
                  .computeIfAbsent(zone, k -> new ArrayList<>())
                  .addAll(scopedList.getReservations());
            }
          }
        }
        request.setPageToken(response.getNextPageToken());
      } while (response.getNextPageToken() != null);
    } catch (GoogleJsonResponseException e) {
      log.error("Failed to list capacity reservations", e);
      throw new PlatformServiceException(
          BAD_REQUEST, "Failed to list capacity reservations: " + e.getMessage());
    }
    return result;
  }

  /**
   * Checks whether YBA created the reservation, by the name and the description that {@code
   * DoCapacityReservation} gives it. Both must match, so that a reservation made by hand is not
   * taken for a YBA one because of its name alone.
   *
   * @param reservation The reservation to check
   * @return true if both the name and the description are the ones YBA generates
   */
  public static boolean isReservationCreatedByYba(Reservation reservation) {
    return reservation != null
        && reservation.getName() != null
        && reservation.getDescription() != null
        && YBA_RESERVATION_NAME_PATTERN.matcher(reservation.getName()).matches()
        && YBA_RESERVATION_DESCRIPTION_PATTERN.matcher(reservation.getDescription()).find();
  }

  /**
   * Checks if a reservation is fully utilized (all reserved instances are in use).
   *
   * @param reservation The reservation to check
   * @return true if inUseCount equals count, false otherwise
   */
  public static boolean isReservationFullyUtilized(Reservation reservation) {
    if (reservation == null || reservation.getSpecificReservation() == null) {
      return false;
    }
    AllocationSpecificSKUReservation specificReservation = reservation.getSpecificReservation();
    Long count = specificReservation.getCount();
    Long inUseCount = specificReservation.getInUseCount();
    return count != null && inUseCount != null && inUseCount.equals(count);
  }

  /**
   * Checks if a reservation is empty (no reserved instances are in use).
   *
   * @param reservation The reservation to check
   * @return true if inUseCount is null or zero, false otherwise
   */
  public static boolean isReservationEmpty(Reservation reservation) {
    if (reservation == null || reservation.getSpecificReservation() == null) {
      return false;
    }
    Long inUseCount = reservation.getSpecificReservation().getInUseCount();
    return inUseCount == null || inUseCount == 0L;
  }

  /**
   * Checks whether the reservation was created at least {@code age} ago, based on its GCP {@code
   * creationTimestamp}.
   *
   * @param reservation The reservation to check
   * @param age Minimum age threshold
   * @return true if the reservation is older than {@code age}; false if younger, missing a
   *     timestamp, or the timestamp cannot be parsed
   */
  public static boolean isReservationOlderThan(Reservation reservation, Duration age) {
    if (reservation == null
        || age == null
        || StringUtils.isBlank(reservation.getCreationTimestamp())) {
      return false;
    }
    try {
      Instant created = OffsetDateTime.parse(reservation.getCreationTimestamp()).toInstant();
      return created.isBefore(Instant.now().minus(age));
    } catch (DateTimeParseException e) {
      log.warn(
          "Failed to parse creationTimestamp '{}' for reservation {}",
          reservation.getCreationTimestamp(),
          reservation.getName(),
          e);
      return false;
    }
  }

  /**
   * Deletes a capacity reservation only if it is currently empty (no instances in use). Re-fetches
   * the reservation before deleting to avoid racing with a newly attaching VM.
   *
   * @param reservationName Name of the reservation to delete
   * @param zone GCP zone where the reservation exists
   * @return true if deleted, false if not empty or not found
   * @throws IOException when connection to GCP fails
   */
  public boolean deleteCapacityReservationIfEmpty(String reservationName, String zone)
      throws IOException {
    log.debug(
        "Checking emptiness of capacity reservation: " + reservationName + " in zone: " + zone);

    com.google.api.services.compute.model.Reservation reservation =
        compute.reservations().get(project, zone, reservationName).execute();

    if (reservation == null) {
      log.warn("Reservation not found: " + reservationName + " in zone: " + zone);
      return false;
    }

    if (!isReservationEmpty(reservation)) {
      Long inUseCount =
          reservation.getSpecificReservation() == null
              ? null
              : reservation.getSpecificReservation().getInUseCount();
      log.info(
          "Reservation "
              + reservationName
              + " is not empty (inUseCount: "
              + inUseCount
              + "). Skipping deletion.");
      return false;
    }

    log.debug("Deleting empty capacity reservation: " + reservationName + " in zone: " + zone);
    Operation response = compute.reservations().delete(project, zone, reservationName).execute();
    operationPoller.waitForOperationCompletion(response);
    log.info(
        "Successfully deleted empty capacity reservation: "
            + reservationName
            + " in zone: "
            + zone);
    return true;
  }

  private Reservation fetchReservationIfExists(String reservationName, String zone)
      throws IOException {
    ReservationList list =
        compute
            .reservations()
            .list(project, zone)
            .setFilter("name = \"" + reservationName + "\"")
            .execute();
    return CollectionUtils.isEmpty(list.getItems()) ? null : list.getItems().get(0);
  }

  /**
   * Instance machine type, persistent data disks ({@link #persistentDataDisks}), and the latest
   * zone-operation start for an update/resize of those disks. The disk resource has no last-resize
   * field. Missing ops time is left null so the caller can fail closed.
   */
  public CloudAPI.NodeDiskSpec describeNodeDataDiskSpec(String zone, String instanceName)
      throws IOException {
    if (StringUtils.isBlank(zone) || StringUtils.isBlank(instanceName)) {
      throw new PlatformServiceException(BAD_REQUEST, "GCP node is missing zone or instance name");
    }
    Instance instance = compute.instances().get(project, zone, instanceName).execute();
    if (instance == null || CollectionUtils.isEmpty(instance.getDisks())) {
      throw new PlatformServiceException(
          BAD_REQUEST, "GCP instance " + instanceName + " has no disks");
    }
    List<CloudAPI.NodeDiskSpec> perDisk = new ArrayList<>();
    for (AttachedDisk attached : persistentDataDisks(instance)) {
      String diskName = CloudAPI.getResourceNameFromResourceUrl(attached.getSource());
      if (StringUtils.isBlank(diskName)) {
        throw new PlatformServiceException(
            BAD_REQUEST, "GCP data disk on " + instanceName + " has no source");
      }
      Disk disk = compute.disks().get(project, zone, diskName).execute();
      perDisk.add(
          new CloudAPI.NodeDiskSpec(
              null,
              toInt(disk.getProvisionedIops()),
              toInt(disk.getProvisionedThroughput()),
              toInt(disk.getSizeGb()),
              latestDiskModifyStart(zone, disk)));
    }
    return CloudAPI.NodeDiskSpec.mergeDataDisks(
        CloudAPI.getResourceNameFromResourceUrl(instance.getMachineType()), perDisk);
  }

  /**
   * Attached disks other than the boot disk ({@code index != 0}, same as ybops), skipping local
   * SSDs ({@code SCRATCH}), which have no disk resource to describe.
   */
  static List<AttachedDisk> persistentDataDisks(Instance instance) {
    return instance.getDisks().stream()
        .filter(d -> d.getIndex() != null && d.getIndex() != 0)
        .filter(d -> !"SCRATCH".equals(d.getType()))
        .collect(Collectors.toList());
  }

  private Instant latestDiskModifyStart(String zone, Disk disk) throws IOException {
    String targetLink = disk.getSelfLink();
    if (StringUtils.isBlank(targetLink)) {
      return null;
    }
    Instant latest = null;
    String pageToken = null;
    String filter = "targetLink eq " + targetLink;
    do {
      Compute.ZoneOperations.List request =
          compute.zoneOperations().list(project, zone).setFilter(filter);
      if (StringUtils.isNotBlank(pageToken)) {
        request.setPageToken(pageToken);
      }
      OperationList operations = request.execute();
      if (operations.getItems() != null) {
        for (Operation operation : operations.getItems()) {
          if (!isDiskModifyOperation(operation.getOperationType())) {
            continue;
          }
          Instant start = parseGcpTime(operation.getStartTime());
          if (start != null && (latest == null || start.isAfter(latest))) {
            latest = start;
          }
        }
      }
      pageToken = operations.getNextPageToken();
    } while (StringUtils.isNotBlank(pageToken));
    return latest;
  }

  private static boolean isDiskModifyOperation(String operationType) {
    if (operationType == null) {
      return false;
    }
    String type = operationType.toLowerCase();
    return type.equals("update")
        || type.equals("resize")
        || type.contains("update")
        || type.contains("resize");
  }

  private static Instant parseGcpTime(String startTime) {
    if (StringUtils.isBlank(startTime)) {
      return null;
    }
    try {
      return OffsetDateTime.parse(startTime).toInstant();
    } catch (DateTimeParseException ignored) {
      return Instant.parse(startTime);
    }
  }

  private static Integer toInt(Long value) {
    return value == null ? null : Math.toIntExact(value);
  }
}
