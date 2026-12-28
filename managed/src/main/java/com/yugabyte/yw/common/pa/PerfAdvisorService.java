/*
 * Copyright 2022 YugabyteDB, Inc. and Contributors
 *
 * Licensed under the Polyform Free Trial License 1.0.0 (the "License"); you
 * may not use this file except in compliance with the License. You
 * may obtain a copy of the License at
 *
 * http://github.com/YugaByte/yugabyte-db/blob/master/licenses/POLYFORM-FREE-TRIAL-LICENSE-1.0.0.txt
 */
package com.yugabyte.yw.common.pa;

import static com.yugabyte.yw.models.helpers.CommonUtils.appendInClause;
import static play.mvc.Http.Status.BAD_REQUEST;
import static play.mvc.Http.Status.INTERNAL_SERVER_ERROR;

import com.yugabyte.yw.common.BeanValidator;
import com.yugabyte.yw.common.PlatformServiceException;
import com.yugabyte.yw.common.config.CustomerConfKeys;
import com.yugabyte.yw.common.config.GlobalConfKeys;
import com.yugabyte.yw.common.config.RuntimeConfGetter;
import com.yugabyte.yw.common.config.UniverseConfKeys;
import com.yugabyte.yw.common.config.impl.RuntimeConfig;
import com.yugabyte.yw.common.config.impl.SettableRuntimeConfigFactory;
import com.yugabyte.yw.common.operator.utils.KubernetesEnvironmentVariables;
import com.yugabyte.yw.forms.PACollectorExt;
import com.yugabyte.yw.forms.PaUniverseInfo;
import com.yugabyte.yw.forms.PaUniverseInfo.SortBy;
import com.yugabyte.yw.forms.paging.PaUniverseApiFilter;
import com.yugabyte.yw.forms.paging.PaUniversePagedApiQuery;
import com.yugabyte.yw.forms.paging.PaUniversePagedApiResponse;
import com.yugabyte.yw.metrics.MetricQueryHelper;
import com.yugabyte.yw.metrics.MetricQueryResponse;
import com.yugabyte.yw.models.AeonIntegration;
import com.yugabyte.yw.models.Customer;
import com.yugabyte.yw.models.PACollector;
import com.yugabyte.yw.models.PerfAdvisorEndpoint;
import com.yugabyte.yw.models.Universe;
import com.yugabyte.yw.models.filters.PACollectorFilter;
import com.yugabyte.yw.models.paging.PagedQuery.SortDirection;
import io.ebean.ExpressionList;
import io.ebean.annotation.Transactional;
import java.util.*;
import java.util.regex.Matcher;
import java.util.regex.Pattern;
import java.util.stream.Collectors;
import java.util.stream.Stream;
import javax.inject.Inject;
import javax.inject.Singleton;
import lombok.extern.slf4j.Slf4j;
import org.apache.commons.collections4.CollectionUtils;
import org.apache.commons.lang3.StringUtils;

@Singleton
@Slf4j
public class PerfAdvisorService {
  // Containers whose memory the Perf Advisor precheck budgets on Kubernetes: the collector
  // itself, and YBA's own Prometheus, which advanced observability remote-writes into.
  static final String K8S_PA_COLLECTOR_CONTAINER = "perf-advisor";
  static final String K8S_PROMETHEUS_CONTAINER = "prometheus";
  // cAdvisor reports an unset limit as 0 (cgroup v2) or close to 2^63 (cgroup v1).
  private static final long UNLIMITED_CGROUP_MEMORY_BYTES = 1L << 62;
  private static final Pattern YUGAWARE_POD_NAME =
      Pattern.compile("([a-z0-9]([-a-z0-9]*[a-z0-9])?)-yugaware-\\d+");

  private final BeanValidator beanValidator;
  private final PerfAdvisorClient client;
  private final RuntimeConfGetter confGetter;
  private final SettableRuntimeConfigFactory configFactory;
  private final MetricQueryHelper metricQueryHelper;

  @Inject
  public PerfAdvisorService(
      BeanValidator beanValidator,
      PerfAdvisorClient client,
      RuntimeConfGetter confGetter,
      SettableRuntimeConfigFactory configFactory,
      MetricQueryHelper metricQueryHelper) {
    this.beanValidator = beanValidator;
    this.client = client;
    this.confGetter = confGetter;
    this.configFactory = configFactory;
    this.metricQueryHelper = metricQueryHelper;
  }

  @Transactional
  public PACollector save(PACollector paCollector, boolean force) {
    return save(paCollector, force, null);
  }

  /**
   * @param customerMetadata the body to PUT, for a caller that has already built it and needs to
   *     know exactly what was sent - see PACollectorSync. Null builds it here.
   */
  public PACollector save(
      PACollector paCollector, boolean force, PerfAdvisorClient.CustomerMetadata customerMetadata) {
    boolean isUpdate = false;
    if (paCollector.getUuid() == null) {
      paCollector.generateUUID();
    } else {
      isUpdate = true;
      PACollector existingConfig =
          getOrBadRequest(paCollector.getCustomerUUID(), paCollector.getUuid());
      if (!force && !existingConfig.getPaUrl().equals(paCollector.getPaUrl())) {
        PACollectorExt.InUseStatus inUseStatus = client.getInUseStatus(existingConfig);
        if (inUseStatus == PACollectorExt.InUseStatus.IN_USE) {
          throw new PlatformServiceException(
              BAD_REQUEST, "Can't change PA Collector URL while collector is in use");
        } else if (inUseStatus == PACollectorExt.InUseStatus.ERROR) {
          throw new PlatformServiceException(
              BAD_REQUEST, "Can't change PA Collector URL while old URL is not accessible");
        }
      }
    }

    validate(paCollector);
    paCollector.setPaUrl(normalizeUrl(paCollector.getPaUrl()));
    paCollector.setMetricsUrl(normalizeUrl(paCollector.getMetricsUrl()));
    paCollector.setYbaUrl(normalizeUrl(paCollector.getYbaUrl()));
    if (customerMetadata == null) {
      client.putCustomerMetadata(paCollector);
    } else {
      client.putCustomerMetadata(paCollector, customerMetadata);
    }
    if (isUpdate) {
      paCollector.update();
    } else {
      paCollector.save();
    }
    return paCollector;
  }

  public PACollector create(PACollector paCollector) {
    return create(paCollector, null);
  }

  /** See {@link #save(PACollector, boolean, PerfAdvisorClient.CustomerMetadata)}. */
  public PACollector create(
      PACollector paCollector, PerfAdvisorClient.CustomerMetadata customerMetadata) {
    validate(paCollector);
    paCollector.setPaUrl(normalizeUrl(paCollector.getPaUrl()));
    paCollector.setMetricsUrl(normalizeUrl(paCollector.getMetricsUrl()));
    paCollector.setYbaUrl(normalizeUrl(paCollector.getYbaUrl()));
    if (customerMetadata == null) {
      client.putCustomerMetadata(paCollector);
    } else {
      client.putCustomerMetadata(paCollector, customerMetadata);
    }
    paCollector.save();
    return paCollector;
  }

  public PACollector get(UUID customerUuid, UUID uuid) {
    if (uuid == null || customerUuid == null) {
      throw new PlatformServiceException(BAD_REQUEST, "Can't get PA Collector by null uuid");
    }
    PACollectorFilter filter =
        PACollectorFilter.builder().customerUuid(customerUuid).uuid(uuid).build();
    return list(filter).stream().findFirst().orElse(null);
  }

  public PACollector getOrBadRequest(UUID customerUUID, UUID uuid) {
    PACollector platform = get(customerUUID, uuid);
    if (platform == null) {
      throw new PlatformServiceException(BAD_REQUEST, "PA Collector not found");
    }
    return platform;
  }

  public List<PACollector> list(PACollectorFilter filter) {
    ExpressionList<PACollector> query = PACollector.createQuery();
    if (CollectionUtils.isNotEmpty(filter.getUuids())) {
      query = appendInClause(PACollector.createQuery(), "uuid", filter.getUuids());
    }
    if (filter.getCustomerUuid() != null) {
      query = query.eq("customerUUID", filter.getCustomerUuid());
    }
    if (filter.getPaUrl() != null) {
      query = query.eq("paUrl", filter.getPaUrl());
    }
    if (filter.getEmbedded() != null) {
      query = query.eq("embedded", filter.getEmbedded());
    }
    return query.findList();
  }

  @Transactional
  public void delete(UUID customerUuid, UUID uuid, boolean force) {
    PACollector platform = getOrBadRequest(customerUuid, uuid);
    try {
      client.deleteCustomerMetadata(platform);
    } catch (PlatformServiceException e) {
      if (!force) {
        throw e;
      }
    }
    platform.delete();
  }

  public PACollectorExt.InUseStatus getInUseStatus(PACollector platform) {
    return client.getInUseStatus(platform);
  }

  public boolean isRegistered(PACollector paCollector, Universe universe) {
    return client.getUniverseMetadata(paCollector, universe.getUniverseUUID()) != null;
  }

  public PerfAdvisorClient.UniverseMetadata getUniverseMetadata(
      PACollector paCollector, Universe universe) {
    return client.getUniverseMetadata(paCollector, universe.getUniverseUUID());
  }

  public List<PerfAdvisorClient.UniverseMetadata> listRegisteredUniverses(PACollector collector) {
    return client.listUniverseMetadata(collector);
  }

  public PaUniversePagedApiResponse pagedListRegisteredUniverses(
      PACollector collector, PaUniversePagedApiQuery apiQuery) {
    List<PerfAdvisorClient.UniverseMetadata> allMetadata = listRegisteredUniverses(collector);
    Map<UUID, String> endpointNames =
        PerfAdvisorEndpoint.createQuery()
            .eq("customerUUID", collector.getCustomerUUID())
            .findList()
            .stream()
            .collect(Collectors.toMap(PerfAdvisorEndpoint::getUuid, PerfAdvisorEndpoint::getName));
    Map<UUID, String> integrationNames =
        AeonIntegration.list(collector.getCustomerUUID()).stream()
            .collect(Collectors.toMap(AeonIntegration::getUuid, AeonIntegration::getName));

    Stream<PaUniverseInfo> infoStream =
        allMetadata.stream()
            // OFF universes are registered automatically; this lists the opted-in ones.
            .filter(meta -> PaRegistrationMode.of(meta).collects())
            .map(
                meta -> {
                  PaUniverseInfo info = new PaUniverseInfo();
                  info.setUniverseUuid(meta.getId());
                  Optional<Universe> universe = Universe.maybeGet(meta.getId());
                  info.setUniverseName(universe.map(Universe::getName).orElse(null));
                  info.setAdvancedObservability(meta.isMetricsExportToPrometheusEnabled());
                  info.setMode(PaRegistrationMode.of(meta));
                  // The collector's export config ids are the uuids of Perf Advisor Endpoints or
                  // Aeon integrations by construction, so the kind and name come from the local
                  // records.
                  UUID destinationUuid =
                      CollectionUtils.isEmpty(meta.getExportConfigIds())
                          ? null
                          : meta.getExportConfigIds().get(0);
                  if (destinationUuid != null && integrationNames.containsKey(destinationUuid)) {
                    info.setAeonIntegrationUuid(destinationUuid);
                    info.setAeonIntegrationName(integrationNames.get(destinationUuid));
                  } else if (destinationUuid != null) {
                    info.setPaEndpointUuid(destinationUuid);
                    info.setPaEndpointName(endpointNames.get(destinationUuid));
                  }
                  return info;
                });

    PaUniverseApiFilter filter = apiQuery.getFilter();
    if (filter != null && StringUtils.isNotEmpty(filter.getUniverseName())) {
      String nameFilter = filter.getUniverseName().toLowerCase();
      infoStream =
          infoStream.filter(
              i ->
                  i.getUniverseName() != null
                      && i.getUniverseName().toLowerCase().contains(nameFilter));
    }

    Comparator<PaUniverseInfo> comparator =
        Comparator.comparing(
            i -> {
              if (apiQuery.getSortBy() == SortBy.universeUuid) {
                return i.getUniverseUuid().toString();
              }
              return i.getUniverseName();
            });
    if (apiQuery.getDirection() == SortDirection.DESC) {
      comparator = comparator.reversed();
    }

    List<PaUniverseInfo> sorted = infoStream.sorted(comparator).toList();

    int totalCount = sorted.size();
    int offset = apiQuery.getOffset();
    int limit = apiQuery.getLimit();
    int fromIndex = Math.min(offset, totalCount);
    int toIndex = Math.min(offset + limit, totalCount);

    PaUniversePagedApiResponse response = new PaUniversePagedApiResponse();
    response.setEntities(sorted.subList(fromIndex, toIndex));
    response.setHasPrev(offset > 0);
    response.setHasNext(toIndex < totalCount);
    response.setTotalCount(totalCount);
    return response;
  }

  /**
   * Per-universe Performance Advisor memory consumption mode used by the memory precheck. The
   * caller passes the current and target modes; the validator looks up the per-node memory budget
   * for each from runtime config and checks that the YBA node has enough headroom for the delta.
   */
  public enum PaMemoryMode {
    /** No PA collection. */
    NONE,
    /** PA collector enabled without advanced observability. */
    COLLECTOR_ONLY,
    /** PA collector enabled with advanced observability. */
    ADVANCED,
    /**
     * PA collector enabled with the data forwarded to an external Perf Advisor. The collector still
     * scrapes in the collector, so it costs the same there as COLLECTOR_ONLY; nothing is stored
     * locally or remote-written, so it costs nothing in prometheus. Charging the full collector
     * budget over-estimates - the local PA database stays empty - but erring high on a memory
     * precheck is the safe direction.
     */
    ONLINE,
  }

  /** The memory mode a registration mode consumes. */
  public static PaMemoryMode toMemoryMode(PaRegistrationMode mode) {
    return switch (mode) {
      case BASIC -> PaMemoryMode.COLLECTOR_ONLY;
      case ADVANCED -> PaMemoryMode.ADVANCED;
      case ONLINE -> PaMemoryMode.ONLINE;
      case OFF -> PaMemoryMode.NONE;
    };
  }

  /**
   * Universe-create precheck for PA auto-registration. Resolves the mode the same way {@link
   * com.yugabyte.yw.commissioner.tasks.subtasks.RegisterUniverseWithPaCollector#run()} does, and is
   * a no-op whenever that subtask would skip (auto-registration off, or no PA Collector).
   */
  public void validateAutoRegistrationMemory(Universe universe) {
    Customer customer = Customer.get(universe.getCustomerId());
    if (!confGetter.getConfForScope(customer, CustomerConfKeys.paAutoRegistrationEnabled)) {
      return;
    }
    if (CollectionUtils.isEmpty(
        list(PACollectorFilter.builder().customerUuid(customer.getUuid()).build()))) {
      return;
    }
    PaMemoryMode targetMode =
        confGetter.getConfForScope(
                customer, CustomerConfKeys.paAutoRegistrationAdvancedObservability)
            ? PaMemoryMode.ADVANCED
            : PaMemoryMode.COLLECTOR_ONLY;
    // A universe being created is never registered yet, so its current PA footprint is NONE.
    validatePerfAdvisorMemory(
        universe,
        PaMemoryMode.NONE,
        targetMode,
        "Cannot create universe with Performance Advisor auto-registration enabled");
  }

  /**
   * Validates that the YBA installation has enough free memory to transition the universe from
   * {@code currentMode} to {@code targetMode}. The PA-collector budget is consumed in the collector
   * (the perf-advisor container on K8s); the advanced-observability budget in YBA's prometheus
   * container. In K8s we validate each container's headroom independently; on VM both run on the
   * same host so we validate the sum against the host's available memory. When the target is the
   * same as or below the current mode (e.g. disabling advanced observability or unregistering) the
   * change frees memory, so this is a no-op.
   *
   * @param actionDescription short human-readable description of the action that triggered the
   *     validation (for example {@code "Cannot register universe with Performance Advisor"}). It is
   *     prefixed onto any BAD_REQUEST message produced by this method so the user can tell which
   *     operation was rejected.
   */
  public void validatePerfAdvisorMemory(
      Universe universe,
      PaMemoryMode currentMode,
      PaMemoryMode targetMode,
      String actionDescription) {
    if (confGetter.getGlobalConf(GlobalConfKeys.skipPaMemoryValidation)) {
      return;
    }

    int additionalCollectorPerNodeMb =
        Math.max(0, yugawareMemoryPerNodeMb(targetMode) - yugawareMemoryPerNodeMb(currentMode));
    int additionalAdvancedPerNodeMb =
        Math.max(0, prometheusMemoryPerNodeMb(targetMode) - prometheusMemoryPerNodeMb(currentMode));
    if (additionalCollectorPerNodeMb == 0 && additionalAdvancedPerNodeMb == 0) {
      return;
    }

    // Count tservers from nodeDetailsSet directly. Universe.getTServers() filters out nodes
    // whose cloud private_ip is not set yet, which is the case while CreateUniverse runs its
    // prechecks - we'd otherwise see 0 tservers and silently skip the validation.
    int tserverCount =
        (int)
            universe.getUniverseDetails().nodeDetailsSet.stream().filter(n -> n.isTserver).count();
    long additionalCollectorMb = (long) tserverCount * additionalCollectorPerNodeMb;
    long additionalAdvancedMb = (long) tserverCount * additionalAdvancedPerNodeMb;

    if (KubernetesEnvironmentVariables.isYbaRunningInKubernetes()) {
      validateK8sContainerMemory(
          K8S_PA_COLLECTOR_CONTAINER,
          additionalCollectorMb,
          tserverCount,
          additionalCollectorPerNodeMb,
          actionDescription);
      validateK8sContainerMemory(
          K8S_PROMETHEUS_CONTAINER,
          additionalAdvancedMb,
          tserverCount,
          additionalAdvancedPerNodeMb,
          actionDescription);
      return;
    }

    long requiredAdditionalMb = additionalCollectorMb + additionalAdvancedMb;
    long availableMemoryMb = getVmAvailableMemoryMb();
    if (availableMemoryMb < 0) {
      throw new PlatformServiceException(
          INTERNAL_SERVER_ERROR, "Could not determine YBA node available memory");
    }
    if (requiredAdditionalMb > availableMemoryMb) {
      int additionalPerNodeMb = additionalCollectorPerNodeMb + additionalAdvancedPerNodeMb;
      throw new PlatformServiceException(
          BAD_REQUEST,
          String.format(
              "%s: this change would require approximately %d MB of additional memory "
                  + "(%d tserver nodes x %d MB/node), but only %d MB is available on the YBA node.",
              actionDescription,
              requiredAdditionalMb,
              tserverCount,
              additionalPerNodeMb,
              availableMemoryMb));
    }
  }

  private void validateK8sContainerMemory(
      String containerName,
      long requiredMb,
      int tserverCount,
      int perNodeMb,
      String actionDescription) {
    if (requiredMb == 0) {
      return;
    }
    long availableMb = getK8sContainerAvailableMemoryMb(containerName);
    if (availableMb < 0) {
      // No limit or usage series: the container has no memory limit or request, cluster metrics
      // aren't scraped (scrapeKubernetesNodes off), or Perf Advisor runs outside this release.
      log.warn(
          "No memory limit or usage metrics for the {} container, skipping its check",
          containerName);
      return;
    }
    if (requiredMb > availableMb) {
      throw new PlatformServiceException(
          BAD_REQUEST,
          String.format(
              "%s: this change would require approximately %d MB of additional memory in"
                  + " container %s (%d tserver nodes x %d MB/node), but only %d MB is available.",
              actionDescription, requiredMb, containerName, tserverCount, perNodeMb, availableMb));
    }
  }

  /** Memory consumed by Performance Advisor data ingestion in the collector, per node. */
  private int yugawareMemoryPerNodeMb(PaMemoryMode mode) {
    switch (mode) {
      case NONE:
        return 0;
      case COLLECTOR_ONLY:
      case ADVANCED:
      case ONLINE:
        return confGetter.getGlobalConf(GlobalConfKeys.paMemoryPerNodePaCollectorMb);
    }
    throw new IllegalArgumentException("Unknown PaMemoryMode: " + mode);
  }

  /**
   * Additional memory consumed in the prometheus container when advanced observability is enabled,
   * per node. This is the increment on top of the collector budget, so the configured
   * advanced-observability total is reduced by the PA collector budget.
   */
  private int prometheusMemoryPerNodeMb(PaMemoryMode mode) {
    switch (mode) {
      case NONE:
      case COLLECTOR_ONLY:
      case ONLINE:
        return 0;
      case ADVANCED:
        int totalMb =
            confGetter.getGlobalConf(GlobalConfKeys.paMemoryPerNodeAdvancedObservabilityMb);
        int collectorMb = confGetter.getGlobalConf(GlobalConfKeys.paMemoryPerNodePaCollectorMb);
        return Math.max(0, totalMb - collectorMb);
    }
    throw new IllegalArgumentException("Unknown PaMemoryMode: " + mode);
  }

  private long getVmAvailableMemoryMb() {
    // Linux node_exporter exposes node_memory_MemAvailable_bytes directly; macOS does not, so
    // we fall back to free + inactive + purgeable (memory the kernel can reclaim without
    // significant impact). The `or` guarantees we pick whichever series the YBA host publishes.
    String query =
        "node_memory_MemAvailable_bytes{job=\"yba-node-exporter\"}"
            + " or ("
            + "node_memory_free_bytes{job=\"yba-node-exporter\"}"
            + " + node_memory_inactive_bytes{job=\"yba-node-exporter\"}"
            + " + node_memory_purgeable_bytes{job=\"yba-node-exporter\"})";
    try {
      ArrayList<MetricQueryResponse.Entry> results = metricQueryHelper.queryDirect(query);
      if (results != null && !results.isEmpty()) {
        double bytes = results.get(0).values.get(0).getRight();
        return (long) (bytes / (1024 * 1024));
      }
    } catch (Exception e) {
      log.warn("Failed to query YBA node available memory from Prometheus", e);
    }
    return -1;
  }

  private long getK8sContainerAvailableMemoryMb(String containerName) {
    String podName = KubernetesEnvironmentVariables.getPodName();
    String namespace = KubernetesEnvironmentVariables.getPodNamespace();
    if (podName == null || namespace == null) {
      return -1;
    }
    String podSelector;
    if (K8S_PA_COLLECTOR_CONTAINER.equals(containerName)) {
      // The collector is the perf-advisor-chart sub-chart's <release>-main Deployment; the release
      // name is what precedes -yugaware-<ordinal> in the yugaware StatefulSet pod name.
      Matcher m = YUGAWARE_POD_NAME.matcher(podName);
      if (!m.matches()) {
        return -1;
      }
      podSelector = String.format("pod_name=~\"%s-main-.*\"", m.group(1));
    } else {
      podSelector = String.format("pod_name=\"%s\"", podName);
    }
    String labels =
        String.format(
            "%s,container_name=\"%s\",namespace=\"%s\"", podSelector, containerName, namespace);
    try {
      // Prefer the configured limit (kube-state-metrics doesn't emit the series when the limit
      // is unset). If the limit is missing or 0, fall back to the configured request - same
      // semantics as the K8s alert templates.
      long capacityBytes =
          queryScalarBytes(
              String.format("max(kube_pod_container_resource_limits_memory_bytes{%s})", labels));
      if (capacityBytes <= 0) {
        // kube-state-metrics is often not deployed; cAdvisor still reports the cgroup limit.
        long cgroupLimitBytes =
            queryScalarBytes(String.format("max(container_spec_memory_limit_bytes{%s})", labels));
        if (cgroupLimitBytes > 0 && cgroupLimitBytes < UNLIMITED_CGROUP_MEMORY_BYTES) {
          capacityBytes = cgroupLimitBytes;
        }
      }
      if (capacityBytes <= 0) {
        capacityBytes =
            queryScalarBytes(
                String.format(
                    "max(kube_pod_container_resource_requests_memory_bytes{%s})", labels));
      }
      if (capacityBytes <= 0) {
        // A request without a limit has no cgroup figure, so only the chart knows it.
        capacityBytes = chartMemoryRequestBytes(containerName);
      }
      boolean prometheus = K8S_PROMETHEUS_CONTAINER.equals(containerName);
      if (capacityBytes <= 0) {
        return -1;
      }
      long usedBytes =
          queryScalarBytes(String.format("max(container_memory_working_set_bytes{%s})", labels));
      if (usedBytes < 0 && prometheus) {
        // No cAdvisor scrape (scrapeKubernetesNodes off): use prometheus' own self-scrape.
        usedBytes = queryScalarBytes("max(process_resident_memory_bytes{job=\"prometheus\"})");
      }
      if (usedBytes < 0) {
        return -1;
      }
      long availableBytes = Math.max(0L, capacityBytes - usedBytes);
      return availableBytes / (1024 * 1024);
    } catch (Exception e) {
      log.warn("Failed to query container memory for {} from Prometheus", containerName, e);
    }
    return -1;
  }

  private static long chartMemoryRequestBytes(String containerName) {
    if (K8S_PROMETHEUS_CONTAINER.equals(containerName)) {
      return KubernetesEnvironmentVariables.getPrometheusMemoryRequestBytes();
    }
    if (K8S_PA_COLLECTOR_CONTAINER.equals(containerName)) {
      return KubernetesEnvironmentVariables.getPaCollectorMemoryRequestBytes();
    }
    return -1;
  }

  /**
   * Runs an instant Prometheus query that is expected to produce a single scalar/series value in
   * bytes and returns it. Returns -1 when the series is missing or the query fails.
   */
  private long queryScalarBytes(String query) {
    ArrayList<MetricQueryResponse.Entry> results = metricQueryHelper.queryDirect(query);
    if (results == null || results.isEmpty()) {
      return -1;
    }
    return (long) (double) results.get(0).values.get(0).getRight();
  }

  public void putUniverse(
      PACollector paCollector,
      Universe universe,
      PaRegistrationMode mode,
      List<UUID> exportConfigIds) {
    RuntimeConfig<Universe> runtimeConfig = configFactory.forUniverse(universe);

    boolean dbQueryApiEnabled =
        runtimeConfig.getBoolean(UniverseConfKeys.enableDbQueryApi.getKey());
    if (mode.collects() && !dbQueryApiEnabled) {
      log.info(
          "Enabling {} for universe {}",
          UniverseConfKeys.enableDbQueryApi.getKey(),
          universe.getUniverseUUID());
      runtimeConfig.setValue(UniverseConfKeys.enableDbQueryApi.getKey(), Boolean.TRUE.toString());
    }

    PerfAdvisorClient.UniverseMetadata universeMetadata =
        new PerfAdvisorClient.UniverseMetadata()
            .setId(universe.getUniverseUUID())
            .setCustomerId(paCollector.getCustomerUUID())
            .setMetricsExportToPrometheusEnabled(mode.isMetricsExportToPrometheusEnabled())
            .setCollectionMode(mode.getCollectionMode())
            .setExportConfigIds(mode.requiresExportConfig() ? exportConfigIds : null)
            .setActiveTableMetricsEnabled(
                runtimeConfig.getBoolean(UniverseConfKeys.paActiveTableMetricsEnabled.getKey()));
    client.putUniverseMetadata(paCollector, universeMetadata);
  }

  /**
   * Sends the universe's current {@code yb.pa.active_table_metrics.enabled} to its PA Collector,
   * keeping the rest of its registration. Does nothing for universes not registered with PA.
   */
  public void syncActiveTableMetrics(Universe universe) {
    UUID collectorUuid = universe.getUniverseDetails().getPaCollectorUuid();
    if (collectorUuid == null) {
      return;
    }
    PACollector collector = get(Customer.get(universe.getCustomerId()).getUuid(), collectorUuid);
    if (collector == null) {
      return;
    }
    PerfAdvisorClient.UniverseMetadata metadata =
        client.getUniverseMetadata(collector, universe.getUniverseUUID());
    if (metadata == null) {
      return;
    }
    boolean enabled =
        configFactory
            .forUniverse(universe)
            .getBoolean(UniverseConfKeys.paActiveTableMetricsEnabled.getKey());
    if (metadata.isActiveTableMetricsEnabled() != enabled) {
      client.putUniverseMetadata(collector, metadata.setActiveTableMetricsEnabled(enabled));
    }
  }

  public List<PerfAdvisorClient.ExportConfig> listExportConfigs(PACollector collector) {
    return client.listExportConfigs(collector);
  }

  public PerfAdvisorClient.ExportConfig getExportConfig(PACollector collector, UUID configUuid) {
    return client.getExportConfig(collector, configUuid);
  }

  public PerfAdvisorClient.ExportConfig createExportConfig(
      PACollector collector, PerfAdvisorClient.ExportConfig config) {
    return client.createExportConfig(collector, config);
  }

  public PerfAdvisorClient.ExportConfig updateExportConfig(
      PACollector collector, PerfAdvisorClient.ExportConfig config) {
    return client.updateExportConfig(collector, config);
  }

  public void deleteExportConfig(PACollector collector, UUID configUuid) {
    client.deleteExportConfig(collector, configUuid);
  }

  public void deleteUniverse(PACollector paCollector, Universe universe) {
    client.deleteUniverseMetadata(paCollector, universe.getUniverseUUID());
  }

  public void deleteUniverse(PACollector paCollector, UUID universeUuid) {
    client.deleteUniverseMetadata(paCollector, universeUuid);
  }

  public void validate(PACollector platform) {
    beanValidator.validate(platform);

    PACollectorFilter filter =
        PACollectorFilter.builder()
            .customerUuid(platform.getCustomerUUID())
            .paUrl(platform.getPaUrl())
            .build();
    List<PACollector> platformWithSameUrl = list(filter);
    if (CollectionUtils.isNotEmpty(platformWithSameUrl)
        && !platformWithSameUrl.get(0).getUuid().equals(platform.getUuid())) {
      beanValidator
          .error()
          .forField("paUrl", "collector with such url already exists.")
          .throwError();
    }
  }

  static String normalizeUrl(String url) {
    if (url.endsWith("/")) {
      return url.substring(0, url.length() - 1);
    }
    return url;
  }
}
