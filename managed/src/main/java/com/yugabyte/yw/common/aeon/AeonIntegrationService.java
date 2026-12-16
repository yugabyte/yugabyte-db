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
import com.yugabyte.yw.common.config.GlobalConfKeys;
import com.yugabyte.yw.common.config.RuntimeConfGetter;
import com.yugabyte.yw.common.pa.PerfAdvisorClient.ExportMetricsType;
import com.yugabyte.yw.common.pa.PerfAdvisorEndpointService;
import com.yugabyte.yw.models.AeonIntegration;
import com.yugabyte.yw.models.Customer;
import com.yugabyte.yw.models.PerfAdvisorEndpoint;
import com.yugabyte.yw.models.Universe;
import com.yugabyte.yw.models.helpers.aeon.AeonIngestKey;
import com.yugabyte.yw.models.helpers.paendpoint.PaEndpointAuth;
import com.yugabyte.yw.models.helpers.paendpoint.PaEndpointAuthType;
import com.yugabyte.yw.models.helpers.paendpoint.PerfAdvisorEndpointType;
import java.net.URI;
import java.time.Clock;
import java.time.Duration;
import java.time.Instant;
import java.util.ArrayList;
import java.util.Date;
import java.util.List;
import java.util.Map;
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
 * collectors push Perf Advisor data to YBM with. Each integration maintains one {@code PA_ONLINE}
 * Perf Advisor Endpoint carrying the current key, so online mode, the export config push and the
 * collector sync treat it like any other endpoint.
 *
 * <p>Keys expire, and {@link #maintainAll} replaces each before it does: it mints the replacement
 * once half the key's lifetime has passed, gives it to every collector using the endpoint, and only
 * then revokes the old key. YBM allows an integration two active keys, the one in use and its
 * replacement, so the old key must be gone before the next rotation.
 */
@Singleton
@Slf4j
public class AeonIntegrationService {

  static final String METRICS_PATH = "/api/v1/otlp/metrics";

  private final YbmIntegrationKeyClient ybm;
  private final PerfAdvisorEndpointService endpointService;
  private final RuntimeConfGetter confGetter;
  private final Clock clock;

  /** Serializes the changes to one integration: an edit, a rotation and the scheduler's tick. */
  private final Map<UUID, Object> locks = new ConcurrentHashMap<>();

  @Inject
  public AeonIntegrationService(
      YbmIntegrationKeyClient ybm,
      PerfAdvisorEndpointService endpointService,
      RuntimeConfGetter confGetter) {
    this(ybm, endpointService, confGetter, Clock.systemUTC());
  }

  @VisibleForTesting
  AeonIntegrationService(
      YbmIntegrationKeyClient ybm,
      PerfAdvisorEndpointService endpointService,
      RuntimeConfGetter confGetter,
      Clock clock) {
    this.ybm = ybm;
    this.endpointService = endpointService;
    this.confGetter = confGetter;
    this.clock = clock;
  }

  /** What a user sets on an integration. A null service key on an edit keeps the stored one. */
  public record Spec(String name, String ybmUrl, String ingestUrl, String serviceKey) {}

  /** Aeon integrations are part of online mode, and share its flag. */
  public void checkEnabled(UUID customerUuid) {
    endpointService.checkEnabled(customerUuid);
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

  /** The Perf Advisor Endpoint the integration maintains. */
  public PerfAdvisorEndpoint endpointOf(AeonIntegration integration) {
    return PerfAdvisorEndpoint.createQuery()
        .eq("aeonIntegrationUuid", integration.getUuid())
        .findOneOrEmpty()
        .orElse(null);
  }

  /**
   * Connects an integration: reads the service key, mints the first ingest key with it, and creates
   * the integration's endpoint. Creating the endpoint probes it from a collector, which presents
   * the new key to YBM's ingest endpoint, so a connection that cannot carry data fails here.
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
    Date now = Date.from(clock.instant());
    integration.setCreateTime(now);
    integration.setUpdateTime(now);
    integration.save();
    try {
      endpointService.createManaged(toEndpoint(integration, new PerfAdvisorEndpoint()));
    } catch (RuntimeException e) {
      integration.delete();
      revokeQuietly(integration, key);
      throw e;
    }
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
      // The endpoint first: it checks its destination before storing anything, so an ingest URL
      // the collectors cannot reach leaves both rows as they were. No transaction spans the two,
      // since that check and the collector pushes are outside calls.
      PerfAdvisorEndpoint endpoint = endpointOf(integration);
      if (endpoint != null) {
        endpointService.updateManaged(toEndpoint(integration, endpoint));
      }
      integration.setUpdateTime(Date.from(clock.instant()));
      integration.update();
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
      PerfAdvisorEndpoint endpoint = endpointOf(integration);
      if (endpoint != null) {
        List<Universe> inUse = endpointService.universesUsing(endpoint);
        if (!inUse.isEmpty()) {
          throw new PlatformServiceException(
              CONFLICT,
              "Aeon integration '"
                  + integration.getName()
                  + "' is still used by universes "
                  + inUse.stream().map(Universe::getName).collect(Collectors.joining(", ")));
        }
        endpointService.deleteManaged(endpoint);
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
   *   <li>give the current key to the endpoint and push it to every collector using it;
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
        PerfAdvisorEndpoint endpoint = endpointOf(integration);
        boolean everyCollectorHasCurrent = true;
        if (endpoint != null && !current.getToken().equals(token(endpoint))) {
          everyCollectorHasCurrent =
              endpointService.replaceManagedCredentials(endpoint, tokenAuth(current));
        } else if (endpoint != null && !retiring.isEmpty()) {
          // An earlier push may have missed a collector.
          everyCollectorHasCurrent = endpointService.pushToAllCollectorsUsing(endpoint);
        }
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

  /** The endpoint as the integration describes it, applied onto {@code endpoint}. */
  PerfAdvisorEndpoint toEndpoint(AeonIntegration integration, PerfAdvisorEndpoint endpoint) {
    String ingest = ingestUrl(integration);
    endpoint.setCustomerUUID(integration.getCustomerUUID());
    endpoint.setName(integration.getName());
    endpoint.setType(PerfAdvisorEndpointType.PA_ONLINE);
    endpoint.setAeonIntegrationUuid(integration.getUuid());
    endpoint.setCollectionEndpoint(ingest);
    endpoint.setMetricsEndpoint(ingest + METRICS_PATH);
    endpoint.setMetricsType(ExportMetricsType.otlphttp);
    PaEndpointAuth auth =
        integration.currentKey().map(AeonIntegrationService::tokenAuth).orElse(null);
    endpoint.setCollectionAuth(auth);
    endpoint.setMetricsAuth(auth);
    endpoint.setYbmAccountId(integration.getYbmAccountId().toString());
    endpoint.setYbmProjectId(integration.getYbmProjectId().toString());
    return endpoint;
  }

  /**
   * Where collectors push: the override if set, otherwise YBM's host with {@code ingest.} in front,
   * which is where every YBM environment serves its ingest endpoint.
   */
  public static String ingestUrl(AeonIntegration integration) {
    if (StringUtils.isNotBlank(integration.getIngestUrl())) {
      return StringUtils.removeEnd(integration.getIngestUrl().trim(), "/");
    }
    return "https://ingest." + URI.create(integration.getYbmUrl().trim()).getHost();
  }

  private static PaEndpointAuth tokenAuth(AeonIngestKey key) {
    PaEndpointAuth auth = new PaEndpointAuth();
    auth.setType(PaEndpointAuthType.TOKEN);
    auth.setPassword(key.getToken());
    return auth;
  }

  private static String token(PerfAdvisorEndpoint endpoint) {
    return endpoint.getCollectionAuth() == null ? null : endpoint.getCollectionAuth().getPassword();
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
    integration.setIngestUrl(StringUtils.trimToNull(spec.ingestUrl()));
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
    URI ybmUrl = httpUrl(integration.getYbmUrl(), "ybmUrl");
    if (integration.getIngestUrl() != null) {
      httpUrl(integration.getIngestUrl(), "ingestUrl");
    } else if (!ybmUrl.getHost().contains(".")) {
      throw fieldError(
          "ingestUrl", "is required when the YugabyteDB Aeon URL is not a DNS name in a domain");
    }
    boolean integrationNameTaken =
        list(integration.getCustomerUUID()).stream()
            .anyMatch(
                other ->
                    other.getName().equals(integration.getName())
                        && !other.getUuid().equals(integration.getUuid()));
    // The endpoint the integration maintains carries its name, and endpoint names are unique too.
    boolean endpointNameTaken =
        endpointService.list(integration.getCustomerUUID()).stream()
            .anyMatch(
                endpoint ->
                    endpoint.getName().equals(integration.getName())
                        && !integration.getUuid().equals(endpoint.getAeonIntegrationUuid()));
    if (integrationNameTaken || endpointNameTaken) {
      throw fieldError(
          "name",
          (integrationNameTaken ? "an Aeon integration named '" : "a Perf Advisor Endpoint named '")
              + integration.getName()
              + "' already exists");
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
