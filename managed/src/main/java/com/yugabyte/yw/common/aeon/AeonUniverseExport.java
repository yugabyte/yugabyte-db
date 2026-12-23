// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.common.aeon;

import api.v2.handlers.UniverseManagementHandler;
import com.fasterxml.jackson.core.JsonProcessingException;
import com.fasterxml.jackson.databind.JsonNode;
import com.fasterxml.jackson.databind.node.ArrayNode;
import com.fasterxml.jackson.databind.node.ObjectNode;
import com.google.common.annotations.VisibleForTesting;
import com.yugabyte.yw.models.Customer;
import com.yugabyte.yw.models.CustomerTask;
import com.yugabyte.yw.models.InstanceType;
import com.yugabyte.yw.models.TaskInfo;
import com.yugabyte.yw.models.Universe;
import java.util.ArrayList;
import java.util.Date;
import java.util.LinkedHashMap;
import java.util.LinkedHashSet;
import java.util.List;
import java.util.Map;
import java.util.Optional;
import java.util.Set;
import java.util.UUID;
import javax.inject.Inject;
import javax.inject.Provider;
import javax.inject.Singleton;
import play.libs.Json;

/**
 * What YBA tells YBM about a universe it registers through an Aeon integration: the body of YBM's
 * external-cluster registration.
 *
 * <p>The universe is what YBA's v2 GET universe API returns, with the same redaction: no admin
 * passwords, no secrets, and no sensitive gflag values or Kubernetes overrides - the last two even
 * where yb.api.enable_gflags_sensitive_data_redaction turns them off for the API. It is what YBM
 * already reads from that API for BYOC universes. The providers, instance types and tasks next to
 * it are built here, from the few fields YBM needs.
 */
@Singleton
public class AeonUniverseExport {

  /** The services a universe registered through an integration asks YBM for. */
  static final List<String> SERVICES = List.of("PA_ONLINE");

  /** How many of the universe's finished tasks YBM gets besides the running ones. */
  static final int RECENT_TASKS = 10;

  private final Provider<UniverseManagementHandler> universeHandler;

  @Inject
  public AeonUniverseExport(Provider<UniverseManagementHandler> universeHandler) {
    this.universeHandler = universeHandler;
  }

  /** The registration of {@code universe}. */
  public ObjectNode registration(Universe universe) {
    UniverseManagementHandler handler = universeHandler.get();
    api.v2.models.Universe v2;
    try {
      v2 =
          handler.getUniverse(
              Customer.get(universe.getCustomerId()).getUuid(), universe.getUniverseUUID());
    } catch (JsonProcessingException e) {
      throw new IllegalStateException("Could not describe universe " + universe.getName(), e);
    }
    UniverseManagementHandler.omitAdminPasswords(v2);
    // Gflag values and Kubernetes overrides are redacted whatever the API does with them: YBM never
    // needs them, and they can hold credentials.
    JsonNode described = handler.toRedactedJson(v2, true /* redactGFlags */);

    ObjectNode registration = Json.newObject();
    registration.set("services", Json.toJson(SERVICES));
    registration.set("universe", described);
    registration.set("providers", providers(described));
    registration.set("instance_types", instanceTypes(described));
    registration.set("tasks", tasks(universe.getUniverseUUID()));
    return registration;
  }

  /**
   * The universe's tasks that are running and its latest finished ones, newest first: YBM derives
   * the cluster's state from them.
   */
  static ArrayNode tasks(UUID universeUuid) {
    ArrayNode result = Json.newArray();
    for (CustomerTask task : recentTasks(universeUuid)) {
      ObjectNode node = result.addObject();
      node.put("uuid", task.getTaskUUID().toString());
      node.put("target_uuid", task.getTargetUUID().toString());
      node.put("target", task.getTargetType().name());
      node.put("type", task.getType().name());
      TaskInfo info = task.getTaskInfo();
      if (info != null && info.getTaskState() != null) {
        node.put("status", info.getTaskState().name());
      }
      putTime(node, "create_time", task.getCreateTime());
      putTime(node, "completion_time", task.getCompletionTime());
    }
    return result;
  }

  /**
   * The universe's tasks a push carries: the ones still running, then the latest {@value
   * #RECENT_TASKS} to finish, most recent first.
   */
  static List<CustomerTask> recentTasks(UUID universeUuid) {
    Map<UUID, CustomerTask> tasks = new LinkedHashMap<>();
    CustomerTask.findIncompleteByTargetUUID(universeUuid)
        .forEach(task -> tasks.put(task.getTaskUUID(), task));
    CustomerTask.find
        .query()
        .where()
        .eq("targetUUID", universeUuid)
        .isNotNull("completionTime")
        .orderBy()
        .desc("completionTime")
        .setMaxRows(RECENT_TASKS)
        .findList()
        .forEach(task -> tasks.putIfAbsent(task.getTaskUUID(), task));
    return new ArrayList<>(tasks.values());
  }

  private static void putTime(ObjectNode node, String field, Date time) {
    if (time != null) {
      node.put(field, time.toInstant().toString());
    }
  }

  /** Every provider the universe's clusters run on, with what YBM needs to tell its cloud. */
  private static ArrayNode providers(JsonNode universe) {
    ArrayNode result = Json.newArray();
    for (UUID providerUuid : providerUuids(universe)) {
      com.yugabyte.yw.models.Provider provider = com.yugabyte.yw.models.Provider.get(providerUuid);
      if (provider == null) {
        continue;
      }
      ObjectNode node = result.addObject();
      node.put("uuid", providerUuid.toString());
      node.put("code", provider.getCode());
      kubeconfigProvider(provider).ifPresent(value -> node.put("kubeconfig_provider", value));
    }
    return result;
  }

  private static Optional<String> kubeconfigProvider(com.yugabyte.yw.models.Provider provider) {
    return Optional.ofNullable(provider.getDetails())
        .map(details -> details.getCloudInfo())
        .map(cloudInfo -> cloudInfo.kubernetes)
        .map(kubernetes -> kubernetes.getKubernetesProvider());
  }

  /**
   * The cores and memory of every instance type the universe's clusters name. Kubernetes clusters
   * name none: their resources are in the spec.
   */
  private static ArrayNode instanceTypes(JsonNode universe) {
    ArrayNode result = Json.newArray();
    for (JsonNode cluster : universe.path("spec").path("clusters")) {
      String providerText = cluster.path("provider_spec").path("provider").asText(null);
      if (providerText == null) {
        continue;
      }
      UUID providerUuid = UUID.fromString(providerText);
      for (String code : instanceTypeCodes(cluster.path("node_spec"))) {
        InstanceType type = InstanceType.get(providerUuid, code);
        if (type == null || type.getNumCores() == null || type.getMemSizeGB() == null) {
          continue;
        }
        ObjectNode node = result.addObject();
        node.put("provider_uuid", providerUuid.toString());
        node.put("name", code);
        node.put("num_cores", type.getNumCores());
        node.put("memory_gib", type.getMemSizeGB());
      }
    }
    return result;
  }

  private static Set<UUID> providerUuids(JsonNode universe) {
    Set<UUID> result = new LinkedHashSet<>();
    for (JsonNode cluster : universe.path("spec").path("clusters")) {
      String provider = cluster.path("provider_spec").path("provider").asText(null);
      if (provider != null) {
        result.add(UUID.fromString(provider));
      }
    }
    return result;
  }

  @VisibleForTesting
  static Set<String> instanceTypeCodes(JsonNode nodeSpec) {
    Set<String> result = new LinkedHashSet<>();
    List<JsonNode> specs = new ArrayList<>();
    specs.add(nodeSpec);
    specs.add(nodeSpec.path("tserver"));
    specs.add(nodeSpec.path("master"));
    for (JsonNode az : nodeSpec.path("az_node_spec")) {
      specs.add(az);
      specs.add(az.path("tserver"));
      specs.add(az.path("master"));
    }
    for (JsonNode spec : specs) {
      String code = spec.path("instance_type").asText(null);
      if (code != null && !code.isEmpty()) {
        result.add(code);
      }
    }
    return result;
  }
}
