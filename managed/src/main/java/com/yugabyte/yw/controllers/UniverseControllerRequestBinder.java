/*
 * Copyright 2021 YugabyteDB, Inc. and Contributors
 *
 * Licensed under the Polyform Free Trial License 1.0.0 (the "License"); you
 * may not use this file except in compliance with the License. You
 * may obtain a copy of the License at
 *
 * http://github.com/YugaByte/yugabyte-db/blob/master/licenses/POLYFORM-FREE-TRIAL-LICENSE-1.0.0.txt
 */

package com.yugabyte.yw.controllers;

import static play.mvc.Http.Status.BAD_REQUEST;
import static play.mvc.Http.Status.INTERNAL_SERVER_ERROR;

import com.fasterxml.jackson.core.JsonProcessingException;
import com.fasterxml.jackson.databind.JsonNode;
import com.fasterxml.jackson.databind.ObjectMapper;
import com.fasterxml.jackson.databind.node.ArrayNode;
import com.fasterxml.jackson.databind.node.ObjectNode;
import com.yugabyte.yw.common.KubernetesOverridesRedactor;
import com.yugabyte.yw.common.PlatformServiceException;
import com.yugabyte.yw.common.RedactingService;
import com.yugabyte.yw.common.Util;
import com.yugabyte.yw.common.config.GlobalConfKeys;
import com.yugabyte.yw.common.config.RuntimeConfGetter;
import com.yugabyte.yw.common.gflags.GFlagsUtil;
import com.yugabyte.yw.common.gflags.GFlagsValidation;
import com.yugabyte.yw.common.gflags.SpecificGFlags;
import com.yugabyte.yw.common.inject.StaticInjectorHolder;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams.Cluster;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams.UserIntent;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams.UserIntent.K8SNodeResourceSpec;
import com.yugabyte.yw.forms.UniverseTaskParams.CommunicationPorts;
import com.yugabyte.yw.forms.UpgradeTaskParams;
import com.yugabyte.yw.forms.UpgradeWithGFlags;
import com.yugabyte.yw.models.Customer;
import com.yugabyte.yw.models.InstanceType;
import com.yugabyte.yw.models.Universe;
import com.yugabyte.yw.models.helpers.CommonUtils;
import java.io.IOException;
import java.util.ArrayList;
import java.util.HashMap;
import java.util.List;
import java.util.Map;
import java.util.UUID;
import java.util.function.Consumer;
import javax.annotation.Nullable;
import lombok.extern.slf4j.Slf4j;
import play.libs.Json;
import play.mvc.Http;

/**
 * JSON binding helpers for universe task params; merge logic lives here instead of the controller.
 */
@Slf4j
public class UniverseControllerRequestBinder {

  /**
   * On a FIPS YBA every universe is created with FIPS enabled. A request that omits fipsEnabled
   * gets it enforced; one that explicitly turns it off is rejected rather than silently overridden.
   */
  static void rejectFipsDisabledOnFipsYba(Http.Request request) {
    RuntimeConfGetter runtimeConfGetter =
        StaticInjectorHolder.injector().instanceOf(RuntimeConfGetter.class);
    rejectFipsDisabledOnFipsYba(
        request.body().asJson(),
        runtimeConfGetter.getStaticConf().getBoolean(CommonUtils.FIPS_ENABLED));
  }

  static void rejectFipsDisabledOnFipsYba(JsonNode body, boolean ybaFipsEnabled) {
    JsonNode fipsEnabled = body == null ? null : body.get("fipsEnabled");
    if (ybaFipsEnabled
        && fipsEnabled != null
        && !fipsEnabled.isNull()
        && !fipsEnabled.asBoolean()) {
      throw new PlatformServiceException(
          BAD_REQUEST,
          "YugabyteDB Anywhere is running in FIPS mode, so universes must be created with FIPS"
              + " enabled. Remove fipsEnabled from the request or set it to true.");
    }
  }

  static <T extends UniverseDefinitionTaskParams> T bindFormDataToTaskParams(
      Http.Request request, Class<T> paramType, RuntimeConfGetter confGetter) {
    T taskParams = bindFormDataToTaskParamsWithoutProviderConversion(request, paramType, null);
    // V1 clients send the legacy flat schema; persist/operate on ProviderSpecification.
    Util.convertOldSchemaToProviderSpecifications(confGetter, taskParams);
    return taskParams;
  }

  /**
   * Binds a configure request, which serves both create and edit. On an edit, a left-out port keeps
   * the universe's port: binding fills it with the default, too early for a later merge.
   */
  static <T extends UniverseDefinitionTaskParams> T bindConfigureParams(
      Http.Request request, Class<T> paramType, Customer customer, RuntimeConfGetter confGetter) {
    Universe universe = findCustomerUniverse(request.body().asJson(), customer);
    T taskParams = bindFormDataToTaskParamsWithoutProviderConversion(request, paramType, universe);
    Util.convertOldSchemaToProviderSpecifications(confGetter, taskParams);
    return taskParams;
  }

  /** The customer's universe named by the body's universeUUID, or null. */
  @Nullable
  private static Universe findCustomerUniverse(@Nullable JsonNode body, Customer customer) {
    JsonNode universeUUID = body == null ? null : body.get("universeUUID");
    if (universeUUID == null || !universeUUID.isTextual()) {
      return null;
    }
    try {
      return Universe.maybeGet(UUID.fromString(universeUUID.asText()))
          .filter(u -> u.getCustomerId().equals(customer.getId()))
          .orElse(null);
    } catch (IllegalArgumentException e) {
      // Binding rejects the bad UUID with a 400.
      return null;
    }
  }

  /**
   * Returns current's ports as JSON with the requested ports on top. A key that the request leaves
   * out or sends as null keeps current's port. Any other non-object gives 400.
   */
  static ObjectNode mergePorts(CommunicationPorts current, @Nullable JsonNode requested) {
    ObjectNode merged = Json.mapper().valueToTree(current);
    if (requested == null || requested.isNull()) {
      return merged;
    }
    if (!requested.isObject()) {
      throw new PlatformServiceException(BAD_REQUEST, "communicationPorts must be a JSON object.");
    }
    CommonUtils.deepMerge(merged, requested, true /* skipWritingNulls */);
    return merged;
  }

  /** mergePorts for the body's communicationPorts, as a CommunicationPorts. */
  static CommunicationPorts mergeBodyPorts(CommunicationPorts current, JsonNode body) {
    return Json.fromJson(
        mergePorts(current, body.get("communicationPorts")), CommunicationPorts.class);
  }

  /**
   * Binds JSON to task params without converting old provider fields to ProviderSpecification. Used
   * when the caller will merge with an existing universe first (conversion must run after merge
   * because array fields like providerSpecifications are replaced, not deep-merged).
   */
  private static <T extends UniverseDefinitionTaskParams>
      T bindFormDataToTaskParamsWithoutProviderConversion(
          Http.Request request, Class<T> paramType, @Nullable Universe universe) {
    // Notes about code deleted from here:
    // 1 expectedUniverseVersion - See UniverseDefinitionTaskParams.BaseConverter
    //    We also changed the expectedUniverseVersion to non-primitive so that this logic can be
    //    pushed to post deserialization.
    // 2. encryptionAtRestConfig - See @JsonAlias annotations on the EncryptionAtRestConfig props
    // 3. cluster.userIntent gflags list to maps - TODO

    // This is only for until we need the config switch for Usek8sCustomResources.
    // Once we turn turn default we can remove this.
    // Also eventually we will deprecate instanceType for k8s.
    RuntimeConfGetter runtimeConfGetter =
        StaticInjectorHolder.injector().instanceOf(RuntimeConfGetter.class);

    try {
      ObjectNode formData = (ObjectNode) request.body().asJson();
      List<UniverseDefinitionTaskParams.Cluster> clusters = mapClustersInParams(formData, true);
      ObjectNode bindData = formData;
      if (universe != null) {
        // Binding fills a left-out port with its default, so merge before binding. Merge on a
        // copy, so the audit entry records the ports as sent.
        bindData = formData.deepCopy();
        bindData.set(
            "communicationPorts",
            mergePorts(
                universe.getUniverseDetails().communicationPorts,
                formData.get("communicationPorts")));
      }
      T taskParams = Json.mapper().treeToValue(bindData, paramType);

      taskParams.clusters = clusters;
      taskParams.creatingUser = CommonUtils.getUserFromContext();
      taskParams.platformUrl = request.host();
      if (UniverseDefinitionTaskParams.class.isAssignableFrom(paramType)) {
        // We can get rid of this if when we default to new style resource spec.
        for (Cluster cluster : taskParams.clusters) {
          UserIntent ui = cluster.userIntent;
          if (Util.isKubernetesBasedUniverse(taskParams)) {
            UUID providerUUID = Util.getSingleProviderUUID(ui);
            if (ui.getBaseInstanceType(providerUUID) != null) {
              if (runtimeConfGetter.getGlobalConf(GlobalConfKeys.usek8sCustomResources)) {
                InstanceType instanceType =
                    InstanceType.getOrBadRequest(
                        providerUUID, ui.getBaseInstanceType(providerUUID));
                // set K8s resource spec from instance type data.
                ui.masterK8SNodeResourceSpec = new K8SNodeResourceSpec();
                ui.tserverK8SNodeResourceSpec = new K8SNodeResourceSpec();
                ui.masterK8SNodeResourceSpec.memoryGib = instanceType.getMemSizeGB();
                ui.masterK8SNodeResourceSpec.cpuCoreCount = instanceType.getNumCores();
                ui.tserverK8SNodeResourceSpec.memoryGib = instanceType.getMemSizeGB();
                ui.tserverK8SNodeResourceSpec.cpuCoreCount = instanceType.getNumCores();
              }
            }
          }
        }
      }

      return taskParams;
    } catch (JsonProcessingException exception) {
      throw new PlatformServiceException(
          BAD_REQUEST, "JsonProcessingException parsing request body: " + exception.getMessage());
    }
  }

  /**
   * Binds JSON, merges with the given universe, then fixes provider fields and redacted gflags from
   * DB. Request gflags stay unless a value still contains the platform redaction token.
   */
  static <T extends UniverseDefinitionTaskParams> T bindFormDataToTaskParams(
      Http.Request request, Class<T> paramType, Universe universe, RuntimeConfGetter confGetter) {
    T taskParams = bindFormDataToTaskParamsWithoutProviderConversion(request, paramType, universe);
    if (!RedactingService.isGFlagsSensitiveDataApiRedactionEnabled()) {
      if (Util.isMulticloud(universe)) {
        Util.convertOldSchemaToProviderSpecifications(confGetter, taskParams);
      }
      return taskParams;
    }
    T merged = mergeBoundTaskParamsWithUniverse(taskParams, universe, paramType);
    // Convert after merge so request flat-field updates win and Spec arrays are not replaced
    // with a partial Spec built from the request alone.
    if (Util.isMulticloud(universe)) {
      Util.convertOldSchemaToProviderSpecifications(confGetter, merged);
    }
    return merged;
  }

  /**
   * Merges bound params into universe details then runs copyGFlagsFromUniverseDetails. The merge
   * sets the universe's current version, so the request's expectedUniverseVersion is put back:
   * otherwise a request built from a stale copy of the universe would pass the task's version check
   * and overwrite the changes made since.
   */
  public static <T extends UniverseDefinitionTaskParams> T mergeBoundTaskParamsWithUniverse(
      T taskParams, Universe universe, Class<T> paramType) {
    T merged = mergeWithUniverse(taskParams, universe, paramType);
    if (taskParams.expectedUniverseVersion != null) {
      merged.expectedUniverseVersion = taskParams.expectedUniverseVersion;
    }
    copyGFlagsFromUniverseDetails(merged, universe);
    return merged;
  }

  /**
   * Copies master, tserver, and specific gflags from the stored cluster back into the request
   * params, but only for map entries whose value is the redaction sentinel. specificGFlags is
   * scanned only in per-process and per-AZ maps (gflagGroups is enum names, not secrets). Also
   * restores the REDACTED secrets in Kubernetes overrides from the stored ones.
   */
  private static void copyGFlagsFromUniverseDetails(
      UniverseDefinitionTaskParams taskParams, Universe universe) {
    if (taskParams.clusters == null || universe == null) {
      return;
    }
    if (!RedactingService.isGFlagsSensitiveDataApiRedactionEnabled()) {
      return;
    }
    UniverseDefinitionTaskParams universeDetails = universe.getUniverseDetails();
    if (universeDetails == null || universeDetails.clusters == null) {
      return;
    }
    Map<UUID, UniverseDefinitionTaskParams.Cluster> universeClustersByUuid = new HashMap<>();
    for (UniverseDefinitionTaskParams.Cluster c : universeDetails.clusters) {
      if (c.uuid != null) {
        universeClustersByUuid.put(c.uuid, c);
      }
    }
    for (UniverseDefinitionTaskParams.Cluster paramCluster : taskParams.clusters) {
      if (paramCluster.userIntent == null || paramCluster.uuid == null) {
        continue;
      }
      UniverseDefinitionTaskParams.Cluster universeCluster =
          universeClustersByUuid.get(paramCluster.uuid);
      if (universeCluster == null || universeCluster.userIntent == null) {
        // A new cluster has nothing stored to restore REDACTED from, as on universe create.
        GFlagsUtil.checkNoRedactedGFlagsOnCreate(
            paramCluster.userIntent,
            universeDetails.getPrimaryCluster().userIntent.ybSoftwareVersion,
            StaticInjectorHolder.injector().instanceOf(GFlagsValidation.class));
        continue;
      }
      UserIntent src = universeCluster.userIntent;
      UserIntent dst = paramCluster.userIntent;
      if (mapContainsRedactedPlaceholder(dst.masterGFlags)) {
        dst.masterGFlags =
            src.masterGFlags != null ? new HashMap<>(src.masterGFlags) : new HashMap<>();
      }
      if (mapContainsRedactedPlaceholder(dst.tserverGFlags)) {
        dst.tserverGFlags =
            src.tserverGFlags != null ? new HashMap<>(src.tserverGFlags) : new HashMap<>();
      }
      if (specificGFlagsContainsRedactedPlaceholder(dst.specificGFlags)) {
        dst.specificGFlags = src.specificGFlags == null ? null : src.specificGFlags.clone();
      }
      dst.universeOverrides =
          KubernetesOverridesRedactor.restore(
              src.universeOverrides, dst.universeOverrides, "Kubernetes universe overrides");
      dst.azOverrides = KubernetesOverridesRedactor.restoreAz(src.azOverrides, dst.azOverrides);
    }
  }

  private static boolean mapContainsRedactedPlaceholder(Map<String, String> map) {
    if (map == null) {
      return false;
    }
    String token = RedactingService.SECRET_REPLACEMENT;
    for (String v : map.values()) {
      if (RedactingService.isGFlagRedacted(v)) {
        return true;
      }
    }
    return false;
  }

  // gflagGroups is a list of GroupName enums; no free-text secrets to scan.
  private static boolean specificGFlagsContainsRedactedPlaceholder(SpecificGFlags flags) {
    if (flags == null) {
      return false;
    }
    if (flags.getPerProcessFlags() != null && flags.getPerProcessFlags().value != null) {
      for (Map<String, String> m : flags.getPerProcessFlags().value.values()) {
        if (mapContainsRedactedPlaceholder(m)) {
          return true;
        }
      }
    }
    if (flags.getPerAZ() != null) {
      for (SpecificGFlags.PerProcessFlags pf : flags.getPerAZ().values()) {
        if (pf != null && pf.value != null) {
          for (Map<String, String> m : pf.value.values()) {
            if (mapContainsRedactedPlaceholder(m)) {
              return true;
            }
          }
        }
      }
    }
    return false;
  }

  static <T extends UpgradeTaskParams> T bindFormDataToUpgradeTaskParams(
      Http.Request request, Class<T> paramType, UUID universeUUID, RuntimeConfGetter confGetter) {
    try {
      Universe universe = Universe.getOrBadRequest(universeUUID);
      boolean multicloud = Util.isMulticloud(universe);

      ObjectNode formData = (ObjectNode) request.body().asJson();
      ArrayNode clustersJson = (ArrayNode) formData.get("clusters");
      List<UniverseDefinitionTaskParams.Cluster> clusters = new ArrayList<>();
      if (clustersJson == null || clustersJson.size() == 0) {
        log.debug("No clusters provided, taking current clusters");
        clusters = new ArrayList<>(universe.getUniverseDetails().clusters);
      } else {
        for (JsonNode clusterJson : clustersJson) {
          ObjectNode userIntent = (ObjectNode) clusterJson.get("userIntent");
          JsonNode masterGFlagsNode = null;
          JsonNode tserverGFlagsNode = null;
          JsonNode instanceTagsNode = null;
          JsonNode specificGFlags = null;
          JsonNode userIntentOverrides = null;
          if (userIntent != null) {
            masterGFlagsNode = userIntent.remove("masterGFlags");
            tserverGFlagsNode = userIntent.remove("tserverGFlags");
            instanceTagsNode = userIntent.remove("instanceTags");
            specificGFlags = userIntent.remove("specificGFlags");
            userIntentOverrides = userIntent.remove("userIntentOverrides");
          }
          UniverseDefinitionTaskParams.Cluster currentCluster;
          if (clusterJson.has("uuid")) {
            UUID uuid = UUID.fromString(clusterJson.get("uuid").asText());
            currentCluster = universe.getCluster(uuid);
            if (currentCluster == null) {
              throw new IllegalArgumentException(
                  String.format(
                      "Cluster %s is not found in universe %s", uuid, universe.getUniverseUUID()));
            }
          } else {
            JsonNode clusterType = clusterJson.get("clusterType");
            if (clusterType == null) {
              throw new IllegalArgumentException(
                  String.format(
                      "Unknown cluster in request for universe %s", universe.getUniverseUUID()));
            }
            if (clusterType
                .asText()
                .equals(UniverseDefinitionTaskParams.ClusterType.PRIMARY.toString())) {
              currentCluster = universe.getUniverseDetails().getPrimaryCluster();
            } else {
              if (universe.getUniverseDetails().getReadOnlyClusters().size() != 1) {
                throw new IllegalArgumentException(
                    String.format(
                        "Cannot choose readonly cluster in universe %s (cluster type %s)",
                        universe.getUniverseUUID(), clusterType.asText()));
              }
              currentCluster = universe.getUniverseDetails().getReadOnlyClusters().get(0);
            }
          }
          if (multicloud) {
            Util.convertSingleProviderSpecToOldSchema(confGetter, currentCluster.userIntent);
          }
          JsonNode currentClusterJson = Json.mapper().valueToTree(currentCluster);
          CommonUtils.deepMerge(currentClusterJson, clusterJson);
          UniverseDefinitionTaskParams.Cluster cluster =
              Json.mapper()
                  .treeToValue(currentClusterJson, UniverseDefinitionTaskParams.Cluster.class);

          checkAndAddMapField(masterGFlagsNode, gflags -> cluster.userIntent.masterGFlags = gflags);
          checkAndAddMapField(
              tserverGFlagsNode, gflags -> cluster.userIntent.tserverGFlags = gflags);
          checkAndAddMapField(
              instanceTagsNode,
              tags -> {
                // old flow - using userIntent.
                cluster.userIntent.instanceTags = tags;
                userIntent.put("instanceTags", Json.toJson(tags));
              });
          if (specificGFlags != null) {
            cluster.userIntent.specificGFlags = Json.fromJson(specificGFlags, SpecificGFlags.class);
            userIntent.put("specificGFlags", specificGFlags);
          }
          if (userIntentOverrides != null) {
            cluster.userIntent.setUserIntentOverrides(
                Json.fromJson(
                    userIntentOverrides, UniverseDefinitionTaskParams.UserIntentOverrides.class));
          }
          clusters.add(cluster);
        }
      }
      T taskParams = mergeWithUniverse(formData, universe, paramType);
      taskParams.clusters = clusters;
      taskParams.creatingUser = CommonUtils.getUserFromContext();
      if (formData.has("runOnlyPrechecks")) {
        taskParams.runOnlyPrechecks = formData.get("runOnlyPrechecks").booleanValue();
      }

      // Param classes extending UpgradeWithGFlags (e.g. GFlagsUpgradeParams and ResizeNodeParams)
      // skips this; UpgradeUniverseHandler has separate logic because we need to consider payload
      // gflags too. Other upgrades keep the stored gflags: Kubernetes upgrades pass these clusters'
      // gflags to Helm. copyGFlagsFromUniverseDetails still restores the Kubernetes overrides.
      if (!UpgradeWithGFlags.class.isAssignableFrom(paramType)) {
        copyGFlagsFromUniverseDetails(taskParams, universe);
        GFlagsUtil.keepStoredGFlags(taskParams.clusters, universe);
      }

      // V1 clients send the legacy flat schema; persist/operate on ProviderSpecification.
      if (multicloud) {
        Util.convertOldSchemaToProviderSpecifications(confGetter, taskParams);
      }

      return taskParams;
    } catch (JsonProcessingException exception) {
      throw new PlatformServiceException(
          BAD_REQUEST, "JsonProcessingException parsing request body: " + exception.getMessage());
    }
  }

  public static <T extends UniverseDefinitionTaskParams> T mergeWithUniverse(
      T params, Universe universe, Class<? extends T> paramsClass) {
    try {
      ObjectNode paramsJson = Json.mapper().valueToTree(params);
      if (params.clusters != null && params.clusters.isEmpty()) {
        paramsJson.remove("clusters");
      }
      T result = mergeWithUniverse(paramsJson, universe, paramsClass);
      return result;
    } catch (JsonProcessingException e) {
      throw new PlatformServiceException(
          BAD_REQUEST, "JsonProcessingException parsing request body: " + e.getMessage());
    }
  }

  private static <T extends UniverseDefinitionTaskParams> T mergeWithUniverse(
      ObjectNode paramsJson, Universe universe, Class<T> paramsClass)
      throws JsonProcessingException {
    // Merging with universe details.
    ObjectNode universeDetailsNode = Json.mapper().valueToTree(universe.getUniverseDetails());
    CommonUtils.deepMerge(universeDetailsNode, paramsJson);
    universeDetailsNode.remove("targetXClusterConfigs");
    universeDetailsNode.remove("sourceXClusterConfigs");
    T result = Json.mapper().treeToValue(universeDetailsNode, paramsClass);
    if (!paramsClass.equals(result.getClass())) {
      throw new IllegalStateException(
          "Expected " + paramsClass + " but deserialized to " + result.getClass());
    }
    result.setUniverseUUID(universe.getUniverseUUID());
    result.expectedUniverseVersion = universe.getVersion();
    if (universe.isYbcEnabled()) {
      result.installYbc = true;
      result.setEnableYbc(true);
      result.setYbcSoftwareVersion(universe.getUniverseDetails().getYbcSoftwareVersion());
    }
    return result;
  }

  private static void checkAndAddMapField(
      JsonNode serializedValue, Consumer<Map<String, String>> setter) {
    if (serializedValue == null) {
      return;
    }
    if (serializedValue.isArray()) {
      setter.accept(mapFromKeyValueArray((ArrayNode) serializedValue));
    } else if (serializedValue.isObject()) {
      setter.accept(Json.fromJson(serializedValue, Map.class));
    }
  }

  // Parses params into targetClass and returns that object.
  public static <T> T deepCopy(UniverseDefinitionTaskParams params, Class<T> targetClass) {
    try {
      ObjectMapper mapper = new ObjectMapper();
      return mapper.readValue(mapper.writeValueAsString(params), targetClass);
    } catch (IOException e) {
      String errMsg = "Serialization/Deserialization of universe details failed.";
      log.error(
          String.format(
              "Error in serializing/deserializing UniverseDefinitonTaskParams into %s "
                  + "for universe: %s, UniverseDetails: %s",
              targetClass, params.getUniverseUUID(), CommonUtils.maskObject(params)),
          e);
      throw new PlatformServiceException(INTERNAL_SERVER_ERROR, errMsg);
    }
  }

  /**
   * The ObjectMapper fails to properly map the array of clusters. Given form data, this method does
   * the translation. Each cluster in the array of clusters is expected to conform to the Cluster
   * definitions, especially including the UserIntent.
   *
   * @param formData Parent FormObject for the clusters array.
   * @return A list of deserialized clusters.
   */
  private static List<UniverseDefinitionTaskParams.Cluster> mapClustersInParams(
      ObjectNode formData, boolean failIfNotPresent) throws JsonProcessingException {
    ArrayNode clustersJsonArray = (ArrayNode) formData.get("clusters");
    if (clustersJsonArray == null) {
      if (failIfNotPresent) {
        throw new PlatformServiceException(BAD_REQUEST, "clusters: This field is required");
      } else {
        return new ArrayList<>();
      }
    }

    ArrayNode newClustersJsonArray = Json.newArray();
    List<UniverseDefinitionTaskParams.Cluster> clusters = new ArrayList<>();
    for (int i = 0; i < clustersJsonArray.size(); ++i) {
      ObjectNode clusterJson = (ObjectNode) clustersJsonArray.get(i);
      ObjectNode userIntent = (ObjectNode) clusterJson.get("userIntent");
      if (userIntent == null) {
        if (failIfNotPresent) {
          throw new PlatformServiceException(BAD_REQUEST, "userIntent: This field is required");
        } else {
          newClustersJsonArray.add(clusterJson);
          UniverseDefinitionTaskParams.Cluster cluster =
              (new ObjectMapper())
                  .treeToValue(clusterJson, UniverseDefinitionTaskParams.Cluster.class);
          clusters.add(cluster);
          continue;
        }
      }

      // TODO: (ram) add tests for all these.
      Map<String, String> masterGFlagsMap = serializeGFlagListToMap(userIntent, "masterGFlags");
      Map<String, String> tserverGFlagsMap = serializeGFlagListToMap(userIntent, "tserverGFlags");
      Map<String, String> instanceTags = serializeGFlagListToMap(userIntent, "instanceTags");
      clusterJson.set("userIntent", userIntent);
      newClustersJsonArray.add(clusterJson);
      UniverseDefinitionTaskParams.Cluster cluster =
          (new ObjectMapper()).treeToValue(clusterJson, UniverseDefinitionTaskParams.Cluster.class);
      cluster.userIntent.masterGFlags = masterGFlagsMap;
      cluster.userIntent.tserverGFlags = tserverGFlagsMap;
      // old flow - using UserIntent.
      cluster.userIntent.instanceTags = instanceTags;
      clusters.add(cluster);
    }
    formData.set("clusters", newClustersJsonArray);

    return clusters;
  }

  /**
   * Method serializes the GFlag ObjectNode into a Map and then deletes it from its parent node.
   *
   * @param formNode Parent FormObject for the GFlag Node.
   * @param listType Type of GFlag object
   * @return Serialized JSON array into Map
   */
  private static Map<String, String> serializeGFlagListToMap(ObjectNode formNode, String listType) {
    Map<String, String> gflagMap = new HashMap<>();
    JsonNode formNodeList = formNode.remove(listType);
    if (formNodeList != null) {
      if (formNodeList.isArray()) {
        gflagMap = mapFromKeyValueArray((ArrayNode) formNodeList);
      } else if (formNodeList instanceof ObjectNode) {
        gflagMap = Json.fromJson(formNodeList, Map.class);
      }
    }
    formNode.set(listType, Json.toJson(gflagMap));
    return gflagMap;
  }

  private static Map<String, String> mapFromKeyValueArray(ArrayNode flagNodeArray) {
    Map<String, String> gflagMap = new HashMap<>();
    for (JsonNode gflagNode : flagNodeArray) {
      if (gflagNode.has("name")) {
        gflagMap.put(gflagNode.get("name").asText(), gflagNode.get("value").asText());
      }
    }
    return gflagMap;
  }
}
