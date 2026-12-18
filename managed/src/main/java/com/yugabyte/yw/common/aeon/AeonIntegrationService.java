// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.common.aeon;

import static play.mvc.Http.Status.BAD_REQUEST;
import static play.mvc.Http.Status.CONFLICT;
import static play.mvc.Http.Status.NOT_FOUND;
import static play.mvc.Http.Status.SERVICE_UNAVAILABLE;

import com.google.common.annotations.VisibleForTesting;
import com.google.inject.Inject;
import com.google.inject.Singleton;
import com.yugabyte.yw.common.PlatformServiceException;
import com.yugabyte.yw.common.aeon.YbmIntegrationKeyClient.ListedKey;
import com.yugabyte.yw.common.aeon.YbmIntegrationKeyClient.YbmException;
import com.yugabyte.yw.common.config.CustomerConfKeys;
import com.yugabyte.yw.common.config.GlobalConfKeys;
import com.yugabyte.yw.common.config.RuntimeConfGetter;
import com.yugabyte.yw.common.pa.PerfAdvisorClient;
import com.yugabyte.yw.common.pa.PerfAdvisorClient.ExportAuth;
import com.yugabyte.yw.common.pa.PerfAdvisorClient.ExportAuthType;
import com.yugabyte.yw.common.pa.PerfAdvisorClient.ExportConfig;
import com.yugabyte.yw.common.pa.PerfAdvisorClient.ExportMetricsType;
import com.yugabyte.yw.common.pa.PerfAdvisorService;
import com.yugabyte.yw.models.AeonIntegration;
import com.yugabyte.yw.models.Customer;
import com.yugabyte.yw.models.PACollector;
import com.yugabyte.yw.models.Universe;
import com.yugabyte.yw.models.filters.PACollectorFilter;
import com.yugabyte.yw.models.helpers.aeon.AeonIngestKey;
import java.net.URI;
import java.time.Clock;
import java.time.Duration;
import java.time.Instant;
import java.util.ArrayList;
import java.util.Date;
import java.util.List;
import java.util.Map;
import java.util.Objects;
import java.util.Set;
import java.util.UUID;
import java.util.concurrent.ConcurrentHashMap;
import java.util.stream.Collectors;
import lombok.extern.slf4j.Slf4j;
import org.apache.commons.lang3.StringUtils;
import play.libs.Json;

/**
 * Aeon integrations: YBA's side of a YugabyteDB Anywhere integration in YBM.
 *
 * <p>YBA holds the integration's service key and uses it to mint the integration keys its
 * collectors push Perf Advisor data to YBM with. A universe registered in online mode names the
 * integration as its destination ({@code aeonIntegrationUuid}), and the collectors it is registered
 * to hold the integration as an export config keyed by the integration's uuid. This is separate
 * from Perf Advisor Endpoints, which serve BYOC until it moves to integrations too.
 *
 * <p>Keys expire, and {@link #maintainAll} replaces each before it does: it mints the replacement
 * once half the key's lifetime has passed, gives it to every collector using the integration, and
 * only then revokes the old key. YBM allows an integration two active keys, the one in use and its
 * replacement, so the old key must be gone before the next rotation.
 */
@Singleton
@Slf4j
public class AeonIntegrationService {

  static final String METRICS_PATH = "/api/v1/otlp/metrics";

  /**
   * Prefixed to the integration's name for its export config's name. Perf Advisor wants export
   * config names unique, and Perf Advisor Endpoints are pushed under their own names.
   */
  static final String EXPORT_CONFIG_NAME_PREFIX = "aeon:";

  private final YbmIntegrationKeyClient ybm;
  private final PerfAdvisorClient paClient;
  private final PerfAdvisorService perfAdvisorService;
  private final RuntimeConfGetter confGetter;
  private final Clock clock;

  /** Serializes the changes to one integration: an edit, a rotation and the scheduler's tick. */
  private final Map<UUID, Object> locks = new ConcurrentHashMap<>();

  @Inject
  public AeonIntegrationService(
      YbmIntegrationKeyClient ybm,
      PerfAdvisorClient paClient,
      PerfAdvisorService perfAdvisorService,
      RuntimeConfGetter confGetter) {
    this(ybm, paClient, perfAdvisorService, confGetter, Clock.systemUTC());
  }

  @VisibleForTesting
  AeonIntegrationService(
      YbmIntegrationKeyClient ybm,
      PerfAdvisorClient paClient,
      PerfAdvisorService perfAdvisorService,
      RuntimeConfGetter confGetter,
      Clock clock) {
    this.ybm = ybm;
    this.paClient = paClient;
    this.perfAdvisorService = perfAdvisorService;
    this.confGetter = confGetter;
    this.clock = clock;
  }

  /** What a user sets on an integration. A null service key on an edit keeps the stored one. */
  public record Spec(String name, String ybmUrl, String ingestUrl, String serviceKey) {}

  /** Aeon integrations are part of online mode, and share its flag. */
  public void checkEnabled(UUID customerUuid) {
    Customer customer = Customer.getOrBadRequest(customerUuid);
    if (!confGetter.getConfForScope(customer, CustomerConfKeys.enablePaOnlineMode)) {
      throw new PlatformServiceException(
          BAD_REQUEST,
          "Perf Advisor online mode is not enabled. Set "
              + CustomerConfKeys.enablePaOnlineMode.getKey()
              + " to true to configure Aeon integrations.");
    }
  }

  public List<AeonIntegration> list(UUID customerUuid) {
    return AeonIntegration.list(customerUuid);
  }

  public AeonIntegration getOrNotFound(UUID customerUuid, UUID uuid) {
    return AeonIntegration.get(customerUuid, uuid)
        .orElseThrow(
            () ->
                new PlatformServiceException(NOT_FOUND, "Aeon integration " + uuid + " not found"));
  }

  /** An integration a universe can be registered against; a bad request if there is none. */
  public AeonIntegration getOrBadRequest(UUID customerUuid, UUID uuid) {
    return AeonIntegration.get(customerUuid, uuid)
        .orElseThrow(
            () ->
                new PlatformServiceException(
                    BAD_REQUEST, "Aeon integration " + uuid + " does not exist"));
  }

  /**
   * Connects an integration: reads the service key, mints the first ingest key with it, and probes
   * the ingest endpoint from a collector with that key, so a connection that cannot carry data
   * fails here rather than on the first universe registered against it.
   */
  public AeonIntegration create(UUID customerUuid, Spec spec) {
    if (StringUtils.isBlank(spec.serviceKey())) {
      throw fieldError("serviceKey", "is required");
    }
    AeonServiceKey claims = parseServiceKey(spec.serviceKey());
    AeonIntegration integration = new AeonIntegration();
    integration.setUuid(UUID.randomUUID());
    integration.setCustomerUUID(customerUuid);
    apply(integration, spec, claims);
    validate(integration);

    AeonIngestKey key;
    try {
      key = mint(integration);
    } catch (RuntimeException e) {
      throw toPlatformException(e, integration);
    }
    integration.setIngestKeys(new ArrayList<>(List.of(key)));
    try {
      validateAgainstDestination(integration);
    } catch (RuntimeException e) {
      revokeQuietly(integration, key);
      throw e;
    }
    Date now = Date.from(clock.instant());
    integration.setCreateTime(now);
    integration.setUpdateTime(now);
    integration.save();
    log.info(
        "Connected Aeon integration {} ({}) to YBM integration {}",
        integration.getUuid(),
        integration.getName(),
        integration.getYbmIntegrationId());
    return integration;
  }

  /**
   * Edits an integration. A new service key must belong to the same YBM integration: the stored
   * ingest keys are that integration's, and moving to another is a new connection.
   */
  public AeonIntegration update(UUID customerUuid, UUID uuid, Spec spec) {
    synchronized (lock(uuid)) {
      AeonIntegration integration = getOrNotFound(customerUuid, uuid);
      AeonServiceKey claims =
          StringUtils.isBlank(spec.serviceKey())
              ? claims(integration)
              : parseServiceKey(spec.serviceKey());
      if (!claims.equals(claims(integration))) {
        throw fieldError(
            "serviceKey",
            "belongs to YugabyteDB Aeon integration "
                + claims.integrationId()
                + ", not "
                + integration.getYbmIntegrationId()
                + ". Add a new Aeon integration to connect to another one");
      }
      apply(integration, spec, claims);
      validate(integration);
      // The URL or the key may have changed: check YBM still takes them before storing them.
      try {
        ybm.list(integration.getYbmUrl(), integration.getServiceKey(), claims);
      } catch (RuntimeException e) {
        throw toPlatformException(e, integration);
      }
      // An ingest URL the collectors cannot reach is refused before anything is stored.
      validateAgainstDestination(integration);
      integration.setUpdateTime(Date.from(clock.instant()));
      integration.update();
      // Collectors already holding the integration get the change now; one that misses it gets it
      // from PACollectorSync, which sees the new update time.
      pushToAllCollectorsUsing(integration);
      return integration;
    }
  }

  /**
   * Disconnects an integration, refused while a universe still sends through it. The ingest keys
   * are revoked on a best-effort basis: YBM may be gone already, and a key left behind only
   * expires.
   */
  public void delete(UUID customerUuid, UUID uuid) {
    synchronized (lock(uuid)) {
      AeonIntegration integration = getOrNotFound(customerUuid, uuid);
      List<Universe> inUse = universesUsing(integration);
      if (!inUse.isEmpty()) {
        throw new PlatformServiceException(
            CONFLICT,
            "Aeon integration '"
                + integration.getName()
                + "' is still used by universes "
                + inUse.stream().map(Universe::getName).collect(Collectors.joining(", ")));
      }
      // Best effort: with no universe naming it no collector should still hold it, and a collector
      // that is down must not keep the integration from being removed.
      for (PACollector collector : collectors(customerUuid)) {
        try {
          paClient.deleteExportConfig(collector, integration.getUuid());
        } catch (Exception e) {
          log.warn(
              "Failed to remove export config {} from collector {}",
              integration.getUuid(),
              collector.getUuid(),
              e);
        }
      }
      for (AeonIngestKey key : integration.getIngestKeys()) {
        revokeQuietly(integration, key);
      }
      integration.delete();
      locks.remove(uuid);
      log.info("Disconnected Aeon integration {} ({})", uuid, integration.getName());
    }
  }

  /** Replaces the integration's ingest key now, and reports a failure to the caller. */
  public AeonIntegration rotateNow(UUID customerUuid, UUID uuid) {
    AeonIntegration integration = getOrNotFound(customerUuid, uuid);
    try {
      maintain(integration, true);
    } catch (RuntimeException e) {
      throw toPlatformException(e, integration);
    }
    return getOrNotFound(customerUuid, uuid);
  }

  /** The scheduler's tick: keeps every integration's keys fresh. */
  public void maintainAll() {
    for (Customer customer : Customer.getAll()) {
      for (AeonIntegration integration : list(customer.getUuid())) {
        try {
          maintain(integration, false);
        } catch (RuntimeException e) {
          log.warn(
              "Failed to maintain the ingest keys of Aeon integration {}: {}",
              integration.getUuid(),
              e.getMessage());
        }
      }
    }
  }

  /**
   * Brings one integration's keys to where they should be. Each step is stored before the next, so
   * any step can fail and the next call picks up from there:
   *
   * <ol>
   *   <li>mint a replacement when the current key is due (or {@code force});
   *   <li>push the integration, with that key, to every collector using it;
   *   <li>once every collector has it, revoke the older keys.
   * </ol>
   */
  @VisibleForTesting
  void maintain(AeonIntegration stale, boolean force) {
    synchronized (lock(stale.getUuid())) {
      AeonIntegration integration =
          AeonIntegration.get(stale.getCustomerUUID(), stale.getUuid()).orElse(null);
      if (integration == null) {
        return;
      }
      try {
        AeonIngestKey current = integration.currentKey().orElse(null);
        if (force || current == null || isDue(current)) {
          current = mint(integration);
          integration.getIngestKeys().add(current);
          integration.setUpdateTime(Date.from(clock.instant()));
          integration.update();
          log.info(
              "Minted ingest key {} for Aeon integration {}",
              current.getId(),
              integration.getUuid());
        }
        List<AeonIngestKey> retiring = integration.retiringKeys();
        // Older keys left means the current one may not have reached every collector yet: a new
        // one was just minted, or an earlier push missed a collector.
        boolean everyCollectorHasCurrent =
            retiring.isEmpty() || pushToAllCollectorsUsing(integration);
        if (!everyCollectorHasCurrent) {
          recordError(
              integration,
              "Not every Perf Advisor Collector has the new ingest key yet; the previous key stays"
                  + " valid until they do");
          return;
        }
        for (AeonIngestKey old : retiring) {
          ybm.revoke(
              integration.getYbmUrl(),
              integration.getServiceKey(),
              claims(integration),
              old.getId());
          integration.getIngestKeys().remove(old);
          integration.update();
          log.info(
              "Revoked ingest key {} of Aeon integration {}", old.getId(), integration.getUuid());
        }
        if (integration.getLastError() != null) {
          integration.setLastError(null);
          integration.setLastErrorTime(null);
          integration.update();
        }
      } catch (RuntimeException e) {
        recordError(integration, e.getMessage());
        throw e;
      }
    }
  }

  private boolean isDue(AeonIngestKey key) {
    if (key.getExpiryTime() == null) {
      return false;
    }
    long created = key.getCreateTime().getTime();
    long halfLife = (key.getExpiryTime().getTime() - created) / 2;
    return !clock.instant().isBefore(Instant.ofEpochMilli(created + halfLife));
  }

  /**
   * Mints a key. YBM refuses a third active key with 409; any active key YBA does not hold was left
   * by an attempt that failed before storing it, and nothing can use it, so it is revoked and the
   * mint tried once more.
   */
  private AeonIngestKey mint(AeonIntegration integration) {
    AeonServiceKey claims = claims(integration);
    Duration lifetime = confGetter.getGlobalConf(GlobalConfKeys.aeonIngestKeyLifetime);
    try {
      return ybm.create(integration.getYbmUrl(), integration.getServiceKey(), claims, lifetime);
    } catch (YbmException e) {
      if (e.getStatus() != CONFLICT) {
        throw e;
      }
    }
    Set<UUID> held =
        integration.getIngestKeys() == null
            ? Set.of()
            : integration.getIngestKeys().stream()
                .map(AeonIngestKey::getId)
                .collect(Collectors.toSet());
    for (ListedKey listed :
        ybm.list(integration.getYbmUrl(), integration.getServiceKey(), claims)) {
      if ("ACTIVE".equals(listed.status())
          && YbmIntegrationKeyClient.AUDIENCE.equals(listed.audience())
          && listed.id() != null
          && !held.contains(listed.id())) {
        log.warn(
            "Revoking ingest key {} of YBM integration {}, which Aeon integration {} does not hold",
            listed.id(),
            claims.integrationId(),
            integration.getUuid());
        ybm.revoke(integration.getYbmUrl(), integration.getServiceKey(), claims, listed.id());
      }
    }
    return ybm.create(integration.getYbmUrl(), integration.getServiceKey(), claims, lifetime);
  }

  private void revokeQuietly(AeonIntegration integration, AeonIngestKey key) {
    try {
      ybm.revoke(
          integration.getYbmUrl(), integration.getServiceKey(), claims(integration), key.getId());
    } catch (RuntimeException e) {
      log.warn(
          "Failed to revoke ingest key {} of Aeon integration {}; it expires on {}",
          key.getId(),
          integration.getUuid(),
          key.getExpiryTime(),
          e);
    }
  }

  private void recordError(AeonIntegration integration, String message) {
    integration.setLastError(StringUtils.abbreviate(message, 2000));
    integration.setLastErrorTime(Date.from(clock.instant()));
    integration.update();
  }

  /** The universes registered in online mode against this integration. */
  public List<Universe> universesUsing(AeonIntegration integration) {
    return Universe.getAllWithoutResources(Customer.get(integration.getCustomerUUID())).stream()
        .filter(u -> integration.getUuid().equals(u.getUniverseDetails().getAeonIntegrationUuid()))
        .toList();
  }

  /** Pushes the integration, with its current key, to one collector. */
  public void push(PACollector collector, AeonIntegration integration) {
    paClient.updateExportConfig(collector, toExportConfig(integration));
  }

  /**
   * Pushes the integration to every collector that has a universe using it.
   *
   * @return false if any collector could not be reached or refused it
   */
  public boolean pushToAllCollectorsUsing(AeonIntegration integration) {
    Set<UUID> using =
        universesUsing(integration).stream()
            .map(u -> u.getUniverseDetails().getPaCollectorUuid())
            .filter(Objects::nonNull)
            .collect(Collectors.toSet());
    boolean all = true;
    for (PACollector collector : collectors(integration.getCustomerUUID())) {
      if (!using.contains(collector.getUuid())) {
        continue;
      }
      try {
        push(collector, integration);
      } catch (Exception e) {
        all = false;
        log.warn(
            "Failed to push Aeon integration {} to collector {}",
            integration.getUuid(),
            collector.getUuid(),
            e);
      }
    }
    return all;
  }

  /**
   * Removes an integration's export config from one collector once no universe on that collector
   * uses it. Best effort: the collector refuses while a universe still names it, and
   * PACollectorSync retries the rest.
   */
  public void removeIfUnused(PACollector collector, UUID integrationUuid) {
    boolean stillNeeded =
        Universe.getAllWithoutResources(Customer.get(collector.getCustomerUUID())).stream()
            .anyMatch(
                u ->
                    collector.getUuid().equals(u.getUniverseDetails().getPaCollectorUuid())
                        && integrationUuid.equals(u.getUniverseDetails().getAeonIntegrationUuid()));
    if (stillNeeded) {
      return;
    }
    try {
      paClient.deleteExportConfig(collector, integrationUuid);
    } catch (Exception e) {
      log.warn(
          "Failed to remove export config {} from collector {}",
          integrationUuid,
          collector.getUuid(),
          e);
    }
  }

  /**
   * The integration as a collector's export config, keyed by the integration's uuid. Both endpoints
   * are YBM's ingest endpoint, and both carry the current ingest key as a bearer token.
   */
  public static ExportConfig toExportConfig(AeonIntegration integration) {
    String ingest = integration.getIngestUrl();
    ExportAuth auth =
        integration
            .currentKey()
            .map(key -> new ExportAuth().setType(ExportAuthType.token).setPassword(key.getToken()))
            .orElse(null);
    return new ExportConfig()
        .setId(integration.getUuid())
        .setName(EXPORT_CONFIG_NAME_PREFIX + integration.getName())
        .setCollectionEndpoint(ingest)
        .setCollectionAuth(auth)
        .setMetricsEndpoint(ingest + METRICS_PATH)
        .setMetricsType(ExportMetricsType.otlphttp)
        .setMetricsAuth(auth)
        .setYbmAccountId(integration.getYbmAccountId().toString())
        .setYbmProjectId(integration.getYbmProjectId().toString())
        // YBM wants the whole picture, Perf Advisor's own universe-less metrics included, as it
        // does for an endpoint.
        .setIncludeGlobalPaMetrics(true);
  }

  /**
   * YBM's ingest endpoint for a YBM URL: its host with {@code ingest.} in front, which is where
   * every YBM environment serves it. Null when the host is not a DNS name in a domain.
   */
  public static String defaultIngestUrl(String ybmUrl) {
    String host;
    try {
      host = StringUtils.isBlank(ybmUrl) ? null : URI.create(ybmUrl.trim()).getHost();
    } catch (IllegalArgumentException e) {
      host = null;
    }
    return host == null || !host.contains(".") ? null : "https://ingest." + host;
  }

  /**
   * Probes the ingest endpoint from a collector with the integration's current key: the collector
   * is what will send the data, and YBA may sit in another network. With no collector to probe
   * from, nothing contradicts the integration, and it is stored.
   */
  private void validateAgainstDestination(AeonIntegration integration) {
    List<PACollector> collectors = collectors(integration.getCustomerUUID());
    if (collectors.isEmpty()) {
      log.warn(
          "No PA Collector for customer {}, cannot probe the ingest endpoint of Aeon integration"
              + " {}",
          integration.getCustomerUUID(),
          integration.getName());
      return;
    }
    PerfAdvisorClient.ExportConfigValidationReport report =
        paClient.validateExportConfig(collectors.get(0), toExportConfig(integration));
    if (report == null || report.isValid()) {
      return;
    }
    // Both probed endpoints are the ingest URL, and the key is one YBA just had YBM mint.
    throw fieldError(
        "ingestUrl",
        report.failures().stream()
            .map(PerfAdvisorClient.ExportConfigValidationCheck::getMessage)
            .distinct()
            .collect(Collectors.joining("; ")));
  }

  private List<PACollector> collectors(UUID customerUuid) {
    return perfAdvisorService.list(PACollectorFilter.builder().customerUuid(customerUuid).build());
  }

  private static AeonServiceKey claims(AeonIntegration integration) {
    return new AeonServiceKey(
        integration.getYbmAccountId(),
        integration.getYbmProjectId(),
        integration.getYbmIntegrationId());
  }

  private AeonServiceKey parseServiceKey(String serviceKey) {
    try {
      return AeonServiceKey.parse(serviceKey);
    } catch (IllegalArgumentException e) {
      throw fieldError("serviceKey", e.getMessage());
    }
  }

  private static void apply(AeonIntegration integration, Spec spec, AeonServiceKey claims) {
    integration.setName(StringUtils.trimToNull(spec.name()));
    integration.setYbmUrl(StringUtils.removeEnd(StringUtils.trimToEmpty(spec.ybmUrl()), "/"));
    // The UI fills the ingest URL in from the YBM URL; an API caller that leaves it out gets the
    // same. BYOC sets its own.
    String ingestUrl =
        StringUtils.isNotBlank(spec.ingestUrl())
            ? spec.ingestUrl().trim()
            : defaultIngestUrl(integration.getYbmUrl());
    integration.setIngestUrl(ingestUrl == null ? null : StringUtils.removeEnd(ingestUrl, "/"));
    if (StringUtils.isNotBlank(spec.serviceKey())) {
      integration.setServiceKey(spec.serviceKey().trim());
    }
    integration.setYbmAccountId(claims.accountId());
    integration.setYbmProjectId(claims.projectId());
    integration.setYbmIntegrationId(claims.integrationId());
  }

  private void validate(AeonIntegration integration) {
    if (integration.getName() == null) {
      throw fieldError("name", "is required");
    }
    if (integration.getName().length() > 255) {
      throw fieldError("name", "must be at most 255 characters");
    }
    httpUrl(integration.getYbmUrl(), "ybmUrl");
    if (integration.getIngestUrl() == null) {
      throw fieldError(
          "ingestUrl", "is required when the YugabyteDB Aeon URL is not a DNS name in a domain");
    }
    httpUrl(integration.getIngestUrl(), "ingestUrl");
    boolean nameTaken =
        list(integration.getCustomerUUID()).stream()
            .anyMatch(
                other ->
                    other.getName().equals(integration.getName())
                        && !other.getUuid().equals(integration.getUuid()));
    if (nameTaken) {
      throw fieldError(
          "name", "an Aeon integration named '" + integration.getName() + "' already exists");
    }
  }

  private URI httpUrl(String value, String field) {
    URI uri;
    try {
      uri = StringUtils.isBlank(value) ? null : URI.create(value.trim());
    } catch (IllegalArgumentException e) {
      uri = null;
    }
    if (uri == null
        || uri.getHost() == null
        || !("https".equals(uri.getScheme()) || "http".equals(uri.getScheme()))) {
      throw fieldError(field, "must be an http or https URL");
    }
    return uri;
  }

  /** A 400 naming the field, in the shape {@code BeanValidator} reports field errors in. */
  private static PlatformServiceException fieldError(String field, String message) {
    return new PlatformServiceException(BAD_REQUEST, Json.toJson(Map.of(field, List.of(message))));
  }

  /** What a failed call to YBM means for the user who made the request. */
  private PlatformServiceException toPlatformException(RuntimeException e, AeonIntegration ai) {
    // ApiHelper reports a connection failure as a 500; anything else YBA raised is the answer.
    if (e instanceof PlatformServiceException pse && pse.getHttpStatus() != 500) {
      return pse;
    }
    if (e instanceof YbmException ybmError) {
      int status = ybmError.getStatus();
      if (status == 401 || status == 403) {
        return fieldError(
            "serviceKey",
            "was refused by YugabyteDB Aeon. It may have been revoked, or the address YBA calls"
                + " from may not be in the integration's allow list");
      }
      if (status == 404) {
        return fieldError(
            "serviceKey",
            "names YugabyteDB Aeon integration "
                + ai.getYbmIntegrationId()
                + ", which "
                + ai.getYbmUrl()
                + " does not have");
      }
      if (status == CONFLICT) {
        return new PlatformServiceException(CONFLICT, ybmError.getMessage());
      }
    }
    return new PlatformServiceException(
        SERVICE_UNAVAILABLE,
        "Could not reach YugabyteDB Aeon at " + ai.getYbmUrl() + ": " + e.getMessage());
  }

  private Object lock(UUID uuid) {
    return locks.computeIfAbsent(uuid, id -> new Object());
  }
}
