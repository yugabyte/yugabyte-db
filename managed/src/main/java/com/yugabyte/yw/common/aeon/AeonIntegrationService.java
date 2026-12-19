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
import com.yugabyte.yw.common.aeon.YbmServiceClient.ListedKey;
import com.yugabyte.yw.common.aeon.YbmServiceClient.YbmException;
import com.yugabyte.yw.common.concurrent.KeyLock;
import com.yugabyte.yw.common.config.CustomerConfKeys;
import com.yugabyte.yw.common.config.GlobalConfKeys;
import com.yugabyte.yw.common.config.RuntimeConfGetter;
import com.yugabyte.yw.common.metrics.MetricService;
import com.yugabyte.yw.common.pa.PerfAdvisorClient;
import com.yugabyte.yw.common.pa.PerfAdvisorClient.ExportAuth;
import com.yugabyte.yw.common.pa.PerfAdvisorClient.ExportAuthType;
import com.yugabyte.yw.common.pa.PerfAdvisorClient.ExportConfig;
import com.yugabyte.yw.common.pa.PerfAdvisorClient.ExportMetricsType;
import com.yugabyte.yw.models.AeonIntegration;
import com.yugabyte.yw.models.Customer;
import com.yugabyte.yw.models.Metric;
import com.yugabyte.yw.models.PACollector;
import com.yugabyte.yw.models.PerfAdvisorEndpoint;
import com.yugabyte.yw.models.Universe;
import com.yugabyte.yw.models.filters.MetricFilter;
import com.yugabyte.yw.models.helpers.KnownAlertLabels;
import com.yugabyte.yw.models.helpers.PlatformMetrics;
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
import java.util.function.Consumer;
import java.util.function.Supplier;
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
 * <p>The API methods call YBM directly - it is expected to be available, and its answer is what
 * tells the user whether the service key works - but never a collector. What involves collectors is
 * done by {@code PACollectorSync} on its tick, through the methods below the API ones: give the
 * integration to every collector using it, revoke the older keys once they all have the current
 * one, mint a replacement once a key is half way to expiry, and remove a deleted integration from
 * the collectors. YBM allows an integration two active keys, so the old key must be gone before the
 * next rotation. A step that fails is retried on the next tick; {@code last_error} and the {@code
 * AEON_INTEGRATION_ERROR} alert say what is stuck.
 */
@Singleton
@Slf4j
public class AeonIntegrationService {

  static final String METRICS_PATH = "/api/v1/otlp/metrics";

  private final YbmServiceClient ybm;
  private final PerfAdvisorClient paClient;
  private final RuntimeConfGetter confGetter;
  private final MetricService metricService;
  private final Clock clock;

  /**
   * Serializes the changes to one integration: the API's and the sync loop's. Held across a mint or
   * a revoke, so two never race over YBM's two-active-keys limit, but never across a call to a
   * collector.
   */
  private final KeyLock<UUID> keyLock = new KeyLock<>();

  @Inject
  public AeonIntegrationService(
      YbmServiceClient ybm,
      PerfAdvisorClient paClient,
      RuntimeConfGetter confGetter,
      MetricService metricService) {
    this(ybm, paClient, confGetter, metricService, Clock.systemUTC());
  }

  @VisibleForTesting
  AeonIntegrationService(
      YbmServiceClient ybm,
      PerfAdvisorClient paClient,
      RuntimeConfGetter confGetter,
      MetricService metricService,
      Clock clock) {
    this.ybm = ybm;
    this.paClient = paClient;
    this.confGetter = confGetter;
    this.metricService = metricService;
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

  /** An integration a universe can be registered against: one not being deleted. */
  public AeonIntegration getForRegistration(UUID customerUuid, UUID uuid) {
    AeonIntegration integration =
        AeonIntegration.get(customerUuid, uuid)
            .orElseThrow(
                () ->
                    new PlatformServiceException(
                        BAD_REQUEST, "Aeon integration " + uuid + " does not exist"));
    if (integration.isDeleting()) {
      throw new PlatformServiceException(
          BAD_REQUEST, "Aeon integration '" + integration.getName() + "' is being deleted");
    }
    return integration;
  }

  /**
   * Connects an integration: reads the service key and mints the first integration key with it, so
   * a service key YBM does not take is an error here.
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
    AeonIngestKey first;
    try {
      first = mint(integration);
    } catch (RuntimeException e) {
      throw toPlatformException(e, integration);
    }
    integration.setIngestKeys(new ArrayList<>(List.of(first)));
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
   * ingest keys are that integration's, and moving to another is a new connection. A new URL or key
   * is checked with YBM first. The collectors get the change from the sync loop, which sees the new
   * update time.
   */
  public AeonIntegration update(UUID customerUuid, UUID uuid, Spec spec) {
    return locked(
        uuid,
        () -> {
          AeonIntegration integration = getOrNotFound(customerUuid, uuid);
          refuseIfDeleting(integration);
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
          String ybmUrl = integration.getYbmUrl();
          String serviceKey = integration.getServiceKey();
          apply(integration, spec, claims);
          validate(integration);
          if (!integration.getYbmUrl().equals(ybmUrl)
              || !integration.getServiceKey().equals(serviceKey)) {
            try {
              ybm.list(integration.getYbmUrl(), integration.getServiceKey(), claims);
            } catch (RuntimeException e) {
              throw toPlatformException(e, integration);
            }
          }
          integration.setUpdateTime(Date.from(clock.instant()));
          integration.update();
          return integration;
        });
  }

  /**
   * Deletes an integration, refused while a universe still sends through it. Its keys are revoked
   * in YBM here; then it is marked DELETING, and the sync loop removes it from the collectors and
   * deletes it.
   *
   * <p>A service key YBM no longer takes cannot revoke anything. {@code force} deletes the
   * integration anyway, and the keys it held expire on their own.
   */
  public void delete(UUID customerUuid, UUID uuid, boolean force) {
    locked(
        uuid,
        () -> {
          AeonIntegration integration = getOrNotFound(customerUuid, uuid);
          if (integration.isDeleting()) {
            return null;
          }
          List<Universe> inUse = universesUsing(integration);
          if (!inUse.isEmpty()) {
            throw new PlatformServiceException(
                CONFLICT,
                "Aeon integration '"
                    + integration.getName()
                    + "' is still used by universes "
                    + inUse.stream().map(Universe::getName).collect(Collectors.joining(", ")));
          }
          for (AeonIngestKey key : List.copyOf(integration.getIngestKeys())) {
            try {
              ybm.revoke(
                  integration.getYbmUrl(),
                  integration.getServiceKey(),
                  claims(integration),
                  key.getId());
            } catch (RuntimeException e) {
              if (!force) {
                PlatformServiceException refused = toPlatformException(e, integration);
                throw new PlatformServiceException(
                    refused.getHttpStatus(),
                    "Could not revoke the integration keys: "
                        + describe(e, integration)
                        + ". Delete with force to remove the integration anyway; its keys expire"
                        + " on their own");
              }
              log.warn(
                  "Could not revoke ingest key {} of Aeon integration {}; deleting anyway, it"
                      + " expires on {}",
                  key.getId(),
                  uuid,
                  key.getExpiryTime(),
                  e);
            }
            integration.getIngestKeys().remove(key);
          }
          integration.setState(AeonIntegration.State.DELETING);
          integration.setUpdateTime(Date.from(clock.instant()));
          integration.update();
          log.info("Deleting Aeon integration {} ({})", uuid, integration.getName());
          return null;
        });
  }

  /**
   * Replaces the integration key now. The sync loop gives the new key to the collectors and revokes
   * the old one once they all have it.
   */
  public AeonIntegration rotateNow(UUID customerUuid, UUID uuid) {
    return locked(
        uuid,
        () -> {
          AeonIntegration integration = getOrNotFound(customerUuid, uuid);
          refuseIfDeleting(integration);
          AeonIngestKey minted;
          try {
            minted = mint(integration);
          } catch (RuntimeException e) {
            throw toPlatformException(e, integration);
          }
          integration.getIngestKeys().add(minted);
          integration.setUpdateTime(Date.from(clock.instant()));
          integration.update();
          log.info("Minted ingest key {} for Aeon integration {}", minted.getId(), uuid);
          return integration;
        });
  }

  // The sync loop's side. PACollectorSync runs these on the HA leader, one tick at a time.

  /** Mints a replacement once the current key is half way to expiry. Returns it as stored. */
  public AeonIntegration rotateIfDue(AeonIntegration integration) {
    return locked(
        integration.getUuid(),
        () -> {
          AeonIntegration stored =
              AeonIntegration.get(integration.getCustomerUUID(), integration.getUuid())
                  .orElse(null);
          if (stored == null || stored.isDeleting()) {
            return integration;
          }
          AeonIngestKey current = stored.currentKey().orElse(null);
          if (current != null && !isDue(current)) {
            return stored;
          }
          AeonIngestKey minted = mint(stored);
          stored.getIngestKeys().add(minted);
          stored.setUpdateTime(Date.from(clock.instant()));
          stored.update();
          log.info(
              "Minted ingest key {} for Aeon integration {}", minted.getId(), stored.getUuid());
          return stored;
        });
  }

  /**
   * Revokes the keys other than the current one. Only for an integration every collector using it
   * already holds with its current key.
   */
  public void revokeRetiredKeys(AeonIntegration integration) {
    for (AeonIngestKey old : integration.retiringKeys()) {
      // Under the lock, so it never races a mint over YBM's two-active-keys limit.
      locked(
          integration.getUuid(),
          () -> {
            ybm.revoke(
                integration.getYbmUrl(),
                integration.getServiceKey(),
                claims(integration),
                old.getId());
            return change(
                integration,
                stored -> stored.getIngestKeys().removeIf(k -> k.getId().equals(old.getId())));
          });
      log.info("Revoked ingest key {} of Aeon integration {}", old.getId(), integration.getUuid());
    }
  }

  /**
   * Finishes deleting an integration, whose keys {@link #delete} already revoked: removes it from
   * every collector of the customer, then deletes the row. Throws, leaving the integration in
   * place, if a collector could not be reached.
   */
  public void finishDelete(AeonIntegration integration, List<PACollector> collectors) {
    List<Universe> inUse = universesUsing(integration);
    if (!inUse.isEmpty()) {
      // Registered by a task that was already running when the delete was asked for.
      throw new IllegalStateException(
          "Universes "
              + inUse.stream().map(Universe::getName).collect(Collectors.joining(", "))
              + " were registered against the integration while it was being deleted. Unregister"
              + " them to finish deleting it");
    }
    for (PACollector collector : collectors) {
      try {
        paClient.deleteExportConfig(collector, integration.getUuid());
      } catch (PlatformServiceException e) {
        if (e.getHttpStatus() != NOT_FOUND) {
          throw e;
        }
      }
    }
    locked(
        integration.getUuid(),
        () -> {
          AeonIntegration.get(integration.getCustomerUUID(), integration.getUuid())
              .ifPresent(AeonIntegration::delete);
          return null;
        });
    metricService.delete(
        MetricFilter.builder()
            .metricName(PlatformMetrics.AEON_INTEGRATION_STATUS)
            .sourceUuid(integration.getUuid())
            .build());
    log.info("Deleted Aeon integration {} ({})", integration.getUuid(), integration.getName());
  }

  /**
   * Records how the tick went for an integration: {@code error} is null when everything it had to
   * do succeeded. Feeds last_error and the AEON_INTEGRATION_ERROR alert.
   */
  public void reportStatus(AeonIntegration integration, String error) {
    String lastError = error == null ? null : StringUtils.abbreviate(error, 2000);
    if (!Objects.equals(lastError, integration.getLastError())) {
      change(
          integration,
          stored -> {
            stored.setLastError(lastError);
            stored.setLastErrorTime(lastError == null ? null : Date.from(clock.instant()));
          });
    }
    Metric metric =
        MetricService.buildMetricTemplate(
                PlatformMetrics.AEON_INTEGRATION_STATUS,
                Customer.get(integration.getCustomerUUID()))
            .setSourceUuid(integration.getUuid())
            .setLabel(KnownAlertLabels.SOURCE_UUID, integration.getUuid().toString())
            .setLabel(KnownAlertLabels.SOURCE_NAME, integration.getName())
            .setLabel(KnownAlertLabels.SOURCE_TYPE, "aeon_integration");
    if (lastError == null) {
      metricService.setOkStatusMetric(metric);
    } else {
      metricService.setFailureStatusMetric(metric);
    }
  }

  /** A failure as last_error shows it, in terms of what the user can do about it. */
  public static String describe(Exception e, AeonIntegration integration) {
    if (e instanceof YbmException ybmError) {
      int status = ybmError.getStatus();
      if (status == 401 || status == 403) {
        return "YugabyteDB Aeon refused the service key. It may have been revoked, or the address"
            + " YBA calls from may not be in the integration's allow list";
      }
      if (status == 404) {
        return integration.getYbmUrl()
            + " has no YugabyteDB Anywhere integration "
            + integration.getYbmIntegrationId();
      }
    }
    return e.getMessage();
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
        integration.getIngestKeys().stream().map(AeonIngestKey::getId).collect(Collectors.toSet());
    for (ListedKey listed :
        ybm.list(integration.getYbmUrl(), integration.getServiceKey(), claims)) {
      if ("ACTIVE".equals(listed.status())
          && YbmServiceClient.AUDIENCE.equals(listed.audience())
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

  /** The universes registered in online mode against this integration. */
  public List<Universe> universesUsing(AeonIntegration integration) {
    return Universe.getAllWithoutResources(Customer.get(integration.getCustomerUUID())).stream()
        .filter(u -> integration.getUuid().equals(u.getUniverseDetails().getAeonIntegrationUuid()))
        .toList();
  }

  /** Pushes the integration, with its current key, to one collector. */
  public void push(PACollector collector, AeonIntegration integration) {
    if (integration.currentKey().isEmpty()) {
      throw new IllegalStateException(
          "Aeon integration '" + integration.getName() + "' has no integration key yet");
    }
    paClient.updateExportConfig(collector, toExportConfig(integration));
  }

  /**
   * Removes an integration's export config from one collector once no universe on that collector
   * uses it. Best effort: the collector refuses while a universe still names it, and the sync
   * loop's pass after a restart removes what is left.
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
   * The integration as a collector's export config, keyed by the integration's uuid and named as
   * the integration is. Both endpoints are YBM's ingest endpoint, and both carry the current ingest
   * key as a bearer token. Only the universes' own data is sent: YBM has no use for the collector's
   * universe-less metrics.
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
        .setName(integration.getName())
        .setCollectionEndpoint(ingest)
        .setCollectionAuth(auth)
        .setMetricsEndpoint(ingest + METRICS_PATH)
        .setMetricsType(ExportMetricsType.otlphttp)
        .setMetricsAuth(auth)
        .setYbmAccountId(integration.getYbmAccountId().toString())
        .setYbmProjectId(integration.getYbmProjectId().toString())
        .setIncludeGlobalPaMetrics(false);
  }

  /** What a failed call to YBM means for the user who made the request. */
  private PlatformServiceException toPlatformException(RuntimeException e, AeonIntegration ai) {
    // ApiHelper reports a connection failure as a 500; anything else YBA raised is the answer.
    if (e instanceof PlatformServiceException pse && pse.getHttpStatus() != 500) {
      return pse;
    }
    if (e instanceof YbmException ybmError) {
      int status = ybmError.getStatus();
      if (status == 401 || status == 403 || status == 404) {
        return fieldError("serviceKey", describe(e, ai));
      }
      if (status == CONFLICT) {
        return new PlatformServiceException(CONFLICT, ybmError.getMessage());
      }
    }
    return new PlatformServiceException(
        SERVICE_UNAVAILABLE,
        "Could not reach YugabyteDB Aeon at " + ai.getYbmUrl() + ": " + e.getMessage());
  }

  private void refuseIfDeleting(AeonIntegration integration) {
    if (integration.isDeleting()) {
      throw new PlatformServiceException(
          CONFLICT, "Aeon integration '" + integration.getName() + "' is being deleted");
    }
  }

  /** Applies {@code change} to the integration as stored now, and stores it. */
  private AeonIntegration change(AeonIntegration integration, Consumer<AeonIntegration> change) {
    return locked(
        integration.getUuid(),
        () -> {
          AeonIntegration stored =
              AeonIntegration.get(integration.getCustomerUUID(), integration.getUuid())
                  .orElse(null);
          if (stored == null) {
            return integration;
          }
          change.accept(stored);
          stored.update();
          return stored;
        });
  }

  private <T> T locked(UUID uuid, Supplier<T> body) {
    keyLock.acquireLock(uuid);
    try {
      return body.get();
    } finally {
      keyLock.releaseLock(uuid);
    }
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
    // Collectors hold integrations and Perf Advisor Endpoints side by side, and Perf Advisor wants
    // export config names unique.
    boolean endpointNamed =
        PerfAdvisorEndpoint.createQuery()
            .eq("customerUUID", integration.getCustomerUUID())
            .findList()
            .stream()
            .anyMatch(endpoint -> endpoint.getName().equals(integration.getName()));
    if (endpointNamed) {
      throw fieldError("name", "a Perf Advisor Endpoint is named '" + integration.getName() + "'");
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
}
