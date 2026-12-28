package com.yugabyte.yw.common.pa;

import static com.yugabyte.yw.common.metrics.MetricService.buildMetricTemplate;

import com.google.common.collect.ImmutableList;
import com.yugabyte.yw.common.PlatformScheduler;
import com.yugabyte.yw.common.SwamperHelper;
import com.yugabyte.yw.common.Util;
import com.yugabyte.yw.common.aeon.AeonIntegrationService;
import com.yugabyte.yw.common.aeon.AeonPipelineRefresher;
import com.yugabyte.yw.common.aeon.AeonUniverseRegistrar;
import com.yugabyte.yw.common.audit.otel.YbaOtelCollectorSync;
import com.yugabyte.yw.common.config.CustomerConfKeys;
import com.yugabyte.yw.common.config.GlobalConfKeys;
import com.yugabyte.yw.common.config.RuntimeConfGetter;
import com.yugabyte.yw.common.config.impl.SettableRuntimeConfigFactory;
import com.yugabyte.yw.common.metrics.MetricService;
import com.yugabyte.yw.common.rbac.RoleBindingUtil;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams;
import com.yugabyte.yw.metrics.MetricUrlProvider;
import com.yugabyte.yw.models.AeonIntegration;
import com.yugabyte.yw.models.Customer;
import com.yugabyte.yw.models.HighAvailabilityConfig;
import com.yugabyte.yw.models.PACollector;
import com.yugabyte.yw.models.PerfAdvisorEndpoint;
import com.yugabyte.yw.models.Universe;
import com.yugabyte.yw.models.Users;
import com.yugabyte.yw.models.filters.PACollectorFilter;
import com.yugabyte.yw.models.helpers.PlatformMetrics;
import com.yugabyte.yw.models.rbac.ResourceGroup;
import com.yugabyte.yw.models.rbac.Role;
import com.yugabyte.yw.models.rbac.RoleBinding.RoleBindingType;
import java.time.Duration;
import java.util.ArrayList;
import java.util.Date;
import java.util.HashMap;
import java.util.HashSet;
import java.util.List;
import java.util.Map;
import java.util.Set;
import java.util.UUID;
import java.util.concurrent.ConcurrentHashMap;
import java.util.concurrent.TimeUnit;
import java.util.concurrent.atomic.AtomicBoolean;
import java.util.concurrent.locks.ReentrantLock;
import java.util.function.Consumer;
import javax.inject.Inject;
import javax.inject.Singleton;
import lombok.extern.slf4j.Slf4j;
import org.apache.commons.lang3.StringUtils;

@Singleton
@Slf4j
public class PACollectorSync {

  private final SettableRuntimeConfigFactory configFactory;
  private final PerfAdvisorService perfAdvisorService;
  private final PerfAdvisorClient perfAdvisorClient;
  private final MetricUrlProvider metricUrlProvider;
  private final RoleBindingUtil roleBindingUtil;
  private final PlatformScheduler platformScheduler;
  private final PerfAdvisorEndpointService endpointService;
  private final AeonIntegrationService aeonIntegrationService;
  private final AeonUniverseRegistrar aeonUniverseRegistrar;
  private final AeonPipelineRefresher aeonPipelineRefresher;
  private final RuntimeConfGetter confGetter;
  private final YbaOtelCollectorSync ybaOtelCollectorSync;

  /**
   * What was last pushed to which collector, as the destination's {@code updateTime}. The collector
   * returns passwords masked, so comparing its copy field by field cannot tell a changed credential
   * from an unchanged one - and every push makes the collector dial the destination, so re-pushing
   * on every tick is not an option either. An empty map after a restart is what produces the one
   * full pass on boot.
   */
  private final Map<CollectorDestination, Date> lastSynced = new ConcurrentHashMap<>();

  /**
   * Collectors whose export configs have been reconciled since this process started. The boot pass
   * is what repairs drift left by a restore, a hand edit on the collector, or a push that failed
   * while YBA was down; afterwards removals are handled where they happen, on unregister.
   */
  private final Set<UUID> reconciledCollectors = ConcurrentHashMap.newKeySet();

  private record CollectorDestination(UUID collectorUuid, UUID destinationUuid) {}

  /**
   * Something a universe registered in connected mode sends its data to, as a collector holds it: a
   * Perf Advisor Endpoint or an Aeon integration, each pushed as an export config keyed by its
   * uuid.
   */
  private record Destination(
      String kind,
      Date updateTime,
      Consumer<PACollector> push,
      Consumer<PACollector> removeIfUnused) {}

  /** How long a caller acting on a just-happened change waits for a running sync to finish. */
  private static final Duration SYNC_LOCK_WAIT = Duration.ofSeconds(30);

  /**
   * What was last pushed to each embedded collector, so a tick that changes nothing sends no
   * request. Pushing every minute regardless meant a collector that had merely stopped answering
   * failed the PUT and raised PA_EMBEDDED_COLLECTOR_ERROR - an alert about YBA-side initialization
   * - well before PA_COLLECTOR_DOWN, the one that describes what happened.
   *
   * <p>Empty after a restart, so boot pushes once per collector; that pass is also what now repairs
   * a collector edited out from under YBA.
   */
  private final Map<UUID, EmbeddedCollectorPush> lastPushed = new ConcurrentHashMap<>();

  /** Held for the duration of a sync; see {@link #initializeInternal}. */
  private final ReentrantLock syncLock = new ReentrantLock();

  /** The body, plus the URL and token it is sent with, neither of which is part of the body. */
  private record EmbeddedCollectorPush(
      String paUrl, String paApiToken, PerfAdvisorClient.CustomerMetadata metadata) {}

  private final MetricService metricService;

  /**
   * OFF registrations still to delete since PA metrics were turned off. Set at boot so a removal
   * cut short by a restart is finished.
   */
  private final AtomicBoolean advancedMetricsRemovalPending = new AtomicBoolean(true);

  @Inject
  public PACollectorSync(
      SettableRuntimeConfigFactory configFactory,
      PerfAdvisorService perfAdvisorService,
      PerfAdvisorClient perfAdvisorClient,
      MetricUrlProvider metricUrlProvider,
      RoleBindingUtil roleBindingUtil,
      PlatformScheduler platformScheduler,
      MetricService metricService,
      PerfAdvisorEndpointService endpointService,
      AeonIntegrationService aeonIntegrationService,
      AeonUniverseRegistrar aeonUniverseRegistrar,
      AeonPipelineRefresher aeonPipelineRefresher,
      RuntimeConfGetter confGetter,
      YbaOtelCollectorSync ybaOtelCollectorSync) {
    this.configFactory = configFactory;
    this.perfAdvisorService = perfAdvisorService;
    this.perfAdvisorClient = perfAdvisorClient;
    this.metricUrlProvider = metricUrlProvider;
    this.roleBindingUtil = roleBindingUtil;
    this.platformScheduler = platformScheduler;
    this.metricService = metricService;
    this.endpointService = endpointService;
    this.aeonIntegrationService = aeonIntegrationService;
    this.aeonUniverseRegistrar = aeonUniverseRegistrar;
    this.aeonPipelineRefresher = aeonPipelineRefresher;
    this.confGetter = confGetter;
    this.ybaOtelCollectorSync = ybaOtelCollectorSync;
  }

  public void start() {
    log.info("Started PA Collector sync");
    // Recurring, and runs on followers too. This is what pushes local PA URLs and
    // collection_enabled=false to the embedded PA's customer_metadata; if it only ran on the
    // leader the standby PA would never get its state refreshed after an HA restore, and the
    // collection_enabled gate would never flip after a role change that doesn't restart YBA
    // (yb.ha.shutdown_level=0). Export config convergence is leader-only - see syncExportConfigs.
    platformScheduler.scheduleAlwaysOn(
        getClass().getSimpleName(),
        Duration.ZERO, // InitialDelay
        Duration.ofMinutes(1), // Interval
        this::initializeAll);
  }

  /** The recurring tick. Gives up rather than queue behind a sync that is already running. */
  public void initializeAll() {
    initializeInternal(Customer.getAll(), Duration.ZERO);
  }

  public void initialize(Customer customer) {
    initializeInternal(ImmutableList.of(customer), SYNC_LOCK_WAIT);
  }

  /**
   * Syncs every customer on the scheduler's thread, for a caller that has just promoted this YBA.
   *
   * <p>Off the caller's thread because a promotion must not depend on a call to Perf Advisor that
   * calls straight back into YBA. Not delayed, because by then the switchover flag is clear and
   * {@link HighAvailabilityConfig#isFollower()} - which decides {@code collection_enabled} -
   * reports this instance as the leader.
   */
  public void syncNow() {
    platformScheduler.scheduleOnce(
        getClass().getSimpleName() + "-oneOff", Duration.ZERO, this::syncAllWaitingForTurn);
  }

  private void syncAllWaitingForTurn() {
    initializeInternal(Customer.getAll(), SYNC_LOCK_WAIT);
  }

  /**
   * Runs one sync at a time.
   *
   * <p>The recurring tick and the one-off after a promotion are separate schedules with separate
   * re-entrancy guards, so nothing else keeps them from overlapping, and two syncs in flight leave
   * the collector holding whichever push finished last. Waiting for the lock also orders the
   * post-promotion sync after a tick that started before the promotion, so the new role is what
   * lands on the collector.
   *
   * <p>{@code lockWait} of zero is for the tick - another sync is already doing the work and the
   * next tick is a minute away. Explicit callers wait, but only up to a bound: they hold a request
   * thread or a scheduler thread with a shallow queue.
   */
  private void initializeInternal(List<Customer> customers, Duration lockWait) {
    boolean acquired = false;
    try {
      acquired = syncLock.tryLock(lockWait.toMillis(), TimeUnit.MILLISECONDS);
    } catch (InterruptedException e) {
      Thread.currentThread().interrupt();
      log.warn("Interrupted waiting for the PA collector sync lock");
      return;
    }
    if (!acquired) {
      log.info("Another PA collector sync is in progress, skipping this one");
      return;
    }
    try {
      // Uses isLocalLeader() (not the switchover-aware HighAvailabilityConfig.isFollower())
      // so the post-promotion initialize() call from PlatformReplicationManager, which still
      // runs while isSwitchOverInProgress=true, sees the newly-promoted instance as a leader
      // and takes the leader path.
      boolean isFollower = HighAvailabilityConfig.get().map(c -> !c.isLocalLeader()).orElse(false);
      if (!customers.isEmpty()) {
        syncCustomers(customers, isFollower);
      }
      syncYbaOtelCollector(isFollower);
    } finally {
      syncLock.unlock();
    }
  }

  /**
   * After the customers' integrations are up to date, so a key minted this tick reaches the
   * collector next to YBA in the same tick. Where an old key is revoked in this tick too, the
   * exporter's retries cover the seconds until the new one is written. Without customers there are
   * still logs to export: from a YBA nobody has registered with, and from an HA standby.
   */
  private void syncYbaOtelCollector(boolean isFollower) {
    try {
      ybaOtelCollectorSync.sync(isFollower);
    } catch (Exception e) {
      log.error("Failed to update the collector that exports YBA's own series and logs", e);
    }
  }

  private void syncCustomers(List<Customer> customers, boolean isFollower) {
    String embeddedPaUrl = configFactory.staticApplicationConf().getString("yb.pa.url");
    String embeddedPaToken = configFactory.staticApplicationConf().getString("yb.pa.api_token");
    String platformUrl = configFactory.staticApplicationConf().getString("yb.platform.url");
    long scrapeInterval =
        SwamperHelper.getScrapeIntervalSeconds(configFactory.staticApplicationConf());
    String prometheusUrl = metricUrlProvider.getMetricsInternalUrl();

    if (StringUtils.isNotEmpty(embeddedPaUrl)) {
      boolean paCollectorEnabled =
          configFactory.globalRuntimeConf().getBoolean(CustomerConfKeys.enablePACollector.getKey());
      if (!paCollectorEnabled) {
        log.info("Enabling {}", CustomerConfKeys.enablePACollector.getKey());
        configFactory
            .globalRuntimeConf()
            .setValue(CustomerConfKeys.enablePACollector.getKey(), Boolean.TRUE.toString());
      }
    }

    String metricsUsername =
        configFactory
            .staticApplicationConf()
            .getString(GlobalConfKeys.metricsAuthUsername.getKey());
    String metricsPassword =
        configFactory
            .staticApplicationConf()
            .getString(GlobalConfKeys.metricsAuthPassword.getKey());
    boolean advancedMetrics = confGetter.getGlobalConf(GlobalConfKeys.paAdvancedMetricsEnabled);
    // Cleared up front, so a flag change during this pass isn't lost; set again if a universe was
    // busy.
    boolean removalDue =
        !advancedMetrics && !isFollower && advancedMetricsRemovalPending.getAndSet(false);
    for (Customer customer : customers) {
      try {
        // Ahead of the embedded lifecycle below, which has paths that skip to the next customer.
        // On a very first boot there is no collector yet and this does nothing; the next tick
        // picks it up.
        syncExportConfigs(customer, isFollower);

        // Find the embedded collector using the explicit marker. After an HA restore the
        // paUrl on the row still points at the old active's PA, so URL-based lookup would
        // miss it; the embedded flag is the stable identity.
        List<PACollector> embeddedMatches =
            perfAdvisorService.list(
                PACollectorFilter.builder()
                    .customerUuid(customer.getUuid())
                    .embedded(true)
                    .build());
        PACollector embeddedCollector = embeddedMatches.isEmpty() ? null : embeddedMatches.get(0);

        // On the follower we only need to mark our local collector as hot standby.
        // All other cases we skip.
        if (isFollower && (embeddedCollector == null || StringUtils.isEmpty(embeddedPaUrl))) {
          continue;
        }

        if (StringUtils.isEmpty(embeddedPaUrl) && embeddedCollector == null) {
          continue;
        } else if (StringUtils.isNotEmpty(embeddedPaUrl) && embeddedCollector == null) {
          String paUserEmail = "pa_collector_" + customer.getId() + "@yugabyte.com";
          Users paUser = Users.getByEmail(paUserEmail);
          if (paUser == null) {
            log.info("Creating PA collector service account {}", paUserEmail);
            paUser =
                Users.create(
                    paUserEmail,
                    Util.getRandomPassword(),
                    Users.Role.Admin,
                    customer.getUuid(),
                    false);

            Role adminRole = Role.get(customer.getUuid(), Users.Role.Admin.name());
            ResourceGroup resourceGroup =
                ResourceGroup.getSystemDefaultResourceGroup(customer.getUuid(), paUser);
            roleBindingUtil.createRoleBinding(
                paUser.getUuid(), adminRole.getRoleUUID(), RoleBindingType.System, resourceGroup);
          }
          String apiToken = paUser.upsertApiToken();

          log.info("Adding embedded collector for customer {}", customer.getUuid());
          PACollector collector = new PACollector();
          collector.setUuid(customer.getUuid());
          collector.setPaApiToken(embeddedPaToken);
          collector.setApiToken(apiToken);
          // Normalized before the body is built, or it would differ from what create() stores
          // by a trailing slash and the next tick would push again.
          collector.setPaUrl(PerfAdvisorService.normalizeUrl(embeddedPaUrl));
          collector.setCustomerUUID(customer.getUuid());
          collector.setMetricsUrl(PerfAdvisorService.normalizeUrl(prometheusUrl));
          collector.setMetricsUsername(metricsUsername);
          collector.setMetricsPassword(metricsPassword);
          collector.setYbaUrl(PerfAdvisorService.normalizeUrl(platformUrl));
          collector.setMetricsScrapePeriodSecs(scrapeInterval);
          collector.setEmbedded(true);
          // Built once, then pushed and remembered, so the next tick compares against the body
          // that actually went out. Remembered here too, or that tick would re-push it.
          PerfAdvisorClient.CustomerMetadata metadata =
              perfAdvisorClient.buildCustomerMetadata(collector);
          PACollector created = perfAdvisorService.create(collector, metadata);
          lastPushed.put(
              created.getUuid(),
              new EmbeddedCollectorPush(created.getPaUrl(), created.getPaApiToken(), metadata));
        } else if (StringUtils.isEmpty(embeddedPaUrl) && embeddedCollector != null) {
          log.info("Removing embedded collector for customer {}", customer.getUuid());
          lastPushed.remove(embeddedCollector.getUuid());
          // Delete the local yugaware DB row only - if we don't have embeddedPaUrl - this
          // means that embedded collector is not running and we can't call it's APIs anyway
          embeddedCollector.delete();
          for (Universe universe : Universe.getAllWithoutResources(customer)) {
            if (universe.getUniverseDetails().getPaCollectorUuid() != null
                && universe
                    .getUniverseDetails()
                    .getPaCollectorUuid()
                    .equals(embeddedCollector.getUuid())) {
              Universe.saveDetails(
                  universe.getUniverseUUID(), u -> u.getUniverseDetails().setPaCollectorUuid(null));
            }
          }
        } else {
          // Always update. On the leader this pushes YBA-side changes (URLs, scrape
          // interval, api tokens) to PA. On a follower it re-points the mirrored row at
          // this YBA's LOCAL PA and re-PUTs customer_metadata with collection_enabled=false
          // (see PerfAdvisorClient.putCustomerMetadata, which reads
          // HighAvailabilityConfig.isFollower()) - both mandatory so a role flip that
          // doesn't restart YBA propagates promptly. The row write is clobbered by the
          // next HA sync, but the customer_metadata PUT on the local PA is what actually
          // gates its scraping / anomaly detection.
          embeddedCollector.setPaApiToken(embeddedPaToken);
          embeddedCollector.setPaUrl(PerfAdvisorService.normalizeUrl(embeddedPaUrl));
          embeddedCollector.setMetricsUrl(PerfAdvisorService.normalizeUrl(prometheusUrl));
          embeddedCollector.setMetricsUsername(metricsUsername);
          embeddedCollector.setMetricsPassword(metricsPassword);
          embeddedCollector.setYbaUrl(PerfAdvisorService.normalizeUrl(platformUrl));
          embeddedCollector.setMetricsScrapePeriodSecs(scrapeInterval);
          // Normalized above rather than left to save(), so unchanged values compare equal.
          EmbeddedCollectorPush push =
              new EmbeddedCollectorPush(
                  embeddedCollector.getPaUrl(),
                  embeddedCollector.getPaApiToken(),
                  perfAdvisorClient.buildCustomerMetadata(embeddedCollector));
          if (push.equals(lastPushed.get(embeddedCollector.getUuid()))) {
            log.debug(
                "Embedded collector for customer {} is up to date, skipping update",
                customer.getUuid());
          } else {
            log.info("Updating embedded collector for customer {}", customer.getUuid());
            perfAdvisorService.save(embeddedCollector, true, push.metadata());
            lastPushed.put(embeddedCollector.getUuid(), push);
          }
        }
        if (advancedMetrics && !isFollower) {
          registerForAdvancedMetrics(customer);
        } else if (removalDue && !removeOffRegistrations(customer)) {
          advancedMetricsRemovalPending.set(true);
        }
        metricService.setOkStatusMetric(
            buildMetricTemplate(PlatformMetrics.PA_EMBEDDED_COLLECTOR_INIT_STATUS, customer));
      } catch (Exception e) {
        if (removalDue) {
          advancedMetricsRemovalPending.set(true);
        }
        log.error("Failed to sync PA collectors for customer {}", customer.getUuid(), e);
        metricService.setFailureStatusMetric(
            buildMetricTemplate(PlatformMetrics.PA_EMBEDDED_COLLECTOR_INIT_STATUS, customer));
      }
    }
  }

  /**
   * Registers every universe Perf Advisor doesn't know about with the embedded collector in {@link
   * PaRegistrationMode#OFF}, so PA metrics work without collection. Not a task: nothing about the
   * universe changes. A universe a task holds is registered on the first tick after it.
   */
  private void registerForAdvancedMetrics(Customer customer) {
    PACollector collector = embeddedCollector(customer);
    if (collector == null) {
      return;
    }
    for (Universe snapshot : Universe.getAllWithoutResources(customer)) {
      if (!needsAdvancedMetrics(snapshot)) {
        continue;
      }
      UUID universeUuid = snapshot.getUniverseUUID();
      // Held across the re-check, the PUT and the save. A task freezes the universe under this
      // lock, so it either shows up here as busy or registers after this PUT and wins.
      Universe.UNIVERSE_KEY_LOCK.acquireLock(universeUuid);
      try {
        Universe universe = Universe.maybeGet(universeUuid).orElse(null);
        if (universe == null || !needsAdvancedMetrics(universe)) {
          continue;
        }
        perfAdvisorService.putUniverse(collector, universe, PaRegistrationMode.OFF, null);
        // No version bump, so an edit the user has open isn't rejected as stale.
        Universe.saveDetails(
            universeUuid,
            u -> u.getUniverseDetails().setPaCollectorUuid(collector.getUuid()),
            false);
        log.info("Registered universe {} with PA Collector for PA metrics", universeUuid);
      } catch (Exception e) {
        log.warn(
            "Failed to register universe {} with PA Collector for PA metrics", universeUuid, e);
      } finally {
        Universe.UNIVERSE_KEY_LOCK.releaseLock(universeUuid);
      }
    }
  }

  /** PA can't fetch a paused universe's details; a busy one is picked up once its task ends. */
  private static boolean needsAdvancedMetrics(Universe universe) {
    UniverseDefinitionTaskParams details = universe.getUniverseDetails();
    return details.getPaCollectorUuid() == null
        && !details.universePaused
        && !details.updateInProgress;
  }

  private PACollector embeddedCollector(Customer customer) {
    List<PACollector> embedded =
        perfAdvisorService.list(
            PACollectorFilter.builder().customerUuid(customer.getUuid()).embedded(true).build());
    return embedded.isEmpty() ? null : embedded.get(0);
  }

  /**
   * Deletes every {@link PaRegistrationMode#OFF} registration from the embedded collectors, on the
   * scheduler's thread, retrying each tick until no universe is left behind a task. Run when PA
   * metrics are turned off, which is also what to do before rolling YBA back to a version that
   * would read OFF universes as BASIC.
   */
  public void removeAdvancedMetricsNow() {
    advancedMetricsRemovalPending.set(true);
    syncNow();
  }

  /** Returns false if a universe was busy and has to wait for the next tick. */
  private boolean removeOffRegistrations(Customer customer) {
    PACollector collector = embeddedCollector(customer);
    // Every OFF registration points its universe at the embedded collector.
    if (collector == null
        || Universe.getAllWithoutResources(customer).stream()
            .noneMatch(
                u -> collector.getUuid().equals(u.getUniverseDetails().getPaCollectorUuid()))) {
      return true;
    }
    boolean done = true;
    for (PerfAdvisorClient.UniverseMetadata metadata :
        perfAdvisorService.listRegisteredUniverses(collector)) {
      if (PaRegistrationMode.of(metadata) == PaRegistrationMode.OFF) {
        done &= removeOffRegistration(collector, metadata.getId());
      }
    }
    return done;
  }

  private boolean removeOffRegistration(PACollector collector, UUID universeUuid) {
    // Same lock as registration: a user enabling collection meanwhile must not be undone.
    Universe.UNIVERSE_KEY_LOCK.acquireLock(universeUuid);
    try {
      Universe universe = Universe.maybeGet(universeUuid).orElse(null);
      if (universe != null) {
        if (universe.getUniverseDetails().updateInProgress) {
          return false;
        }
        PerfAdvisorClient.UniverseMetadata current =
            perfAdvisorService.getUniverseMetadata(collector, universe);
        if (current == null || PaRegistrationMode.of(current) != PaRegistrationMode.OFF) {
          return true;
        }
      }
      perfAdvisorService.deleteUniverse(collector, universeUuid);
      if (universe != null) {
        Universe.saveDetails(
            universeUuid, u -> u.getUniverseDetails().setPaCollectorUuid(null), false);
      }
      log.info("Removed universe {} from PA Collector: PA metrics are off", universeUuid);
      return true;
    } catch (Exception e) {
      log.warn("Failed to remove universe {} from PA Collector", universeUuid, e);
      return false;
    } finally {
      Universe.UNIVERSE_KEY_LOCK.releaseLock(universeUuid);
    }
  }

  /**
   * Brings each collector's export configs in line with the destinations - Perf Advisor Endpoints
   * and Aeon integrations - the universes registered to it actually use.
   *
   * <p>Pushes only what changed. Every push makes the collector open a connection to the
   * destination, so a tick where nothing moved issues no requests at all; the state that makes that
   * possible is {@link #lastSynced}, and the one full pass per process start is what repairs drift
   * this class cannot otherwise see.
   */
  private void syncExportConfigs(Customer customer, boolean isFollower) {
    if (isFollower) {
      // A follower's embedded PA is a PA standby, and Perf Advisor refuses export config writes
      // anywhere but its leader. The standby gets them through PA's own HA replication instead.
      return;
    }
    // enablePaOnlineMode is not checked: it gates setting up connected mode, and cannot be turned
    // off while an Aeon integration or Perf Advisor Endpoint exists (EnablePaOnlineModeValidator).

    List<PACollector> collectors =
        perfAdvisorService.list(
            PACollectorFilter.builder().customerUuid(customer.getUuid()).build());

    // Aeon integrations' keys first, so a key minted now goes out with this tick's pushes. What
    // goes wrong for a destination is collected here; an integration's is reported once per tick.
    Map<UUID, String> destinationErrors = new HashMap<>();
    List<AeonIntegration> integrations = new ArrayList<>();
    for (AeonIntegration integration : aeonIntegrationService.list(customer.getUuid())) {
      try {
        integrations.add(aeonIntegrationService.rotateIfDue(integration));
      } catch (Exception e) {
        log.warn("Failed to mint an ingest key for Aeon integration {}", integration.getUuid(), e);
        destinationErrors.put(
            integration.getUuid(), AeonIntegrationService.describe(e, integration));
        integrations.add(integration);
      }
    }

    Map<UUID, Destination> byUuid = new HashMap<>();
    for (PerfAdvisorEndpoint endpoint : endpointService.list(customer.getUuid())) {
      byUuid.put(
          endpoint.getUuid(),
          new Destination(
              "Perf Advisor Endpoint",
              endpoint.getUpdateTime(),
              collector -> endpointService.push(collector, endpoint),
              collector -> endpointService.removeIfUnused(collector, endpoint.getUuid())));
    }
    // Integrations being deleted included, so the pass below still recognizes them as this YBA's.
    for (AeonIntegration integration : integrations) {
      byUuid.put(
          integration.getUuid(),
          new Destination(
              "Aeon integration",
              integration.getUpdateTime(),
              collector -> aeonIntegrationService.push(collector, integration),
              collector ->
                  aeonIntegrationService.removeIfUnused(collector, integration.getUuid())));
    }

    Set<Universe> universes = Universe.getAllWithoutResources(customer);
    for (PACollector collector : collectors) {
      Set<UUID> needed = new HashSet<>();
      for (Universe universe : universes) {
        if (!collector.getUuid().equals(universe.getUniverseDetails().getPaCollectorUuid())) {
          continue;
        }
        UUID endpointUuid = universe.getUniverseDetails().getPaEndpointUuid();
        if (endpointUuid != null) {
          needed.add(endpointUuid);
        }
        UUID integrationUuid = universe.getUniverseDetails().getAeonIntegrationUuid();
        if (integrationUuid != null) {
          needed.add(integrationUuid);
        }
      }

      for (UUID destinationUuid : needed) {
        Destination destination = byUuid.get(destinationUuid);
        if (destination == null) {
          log.warn(
              "Universe on collector {} references destination {}, which no longer exists",
              collector.getUuid(),
              destinationUuid);
          continue;
        }
        CollectorDestination key = new CollectorDestination(collector.getUuid(), destinationUuid);
        Date synced = lastSynced.get(key);
        if (synced != null && !destination.updateTime().after(synced)) {
          continue;
        }
        try {
          destination.push().accept(collector);
          // Recorded only on success, so a failure is retried on the next tick.
          lastSynced.put(key, destination.updateTime());
          log.info(
              "Synced {} {} to collector {}",
              destination.kind(),
              destinationUuid,
              collector.getUuid());
        } catch (Exception e) {
          log.warn(
              "Failed to sync {} {} to collector {}",
              destination.kind(),
              destinationUuid,
              collector.getUuid(),
              e);
          destinationErrors.putIfAbsent(
              destinationUuid,
              "Could not give the "
                  + destination.kind()
                  + " to Perf Advisor Collector "
                  + collector.getPaUrl()
                  + ": "
                  + e.getMessage());
        }
      }

      // Only this customer's endpoints and integrations are ever removed, so with none there is
      // nothing to look for, and a customer that never set up connected mode sends no requests.
      if (byUuid.isEmpty() || reconciledCollectors.contains(collector.getUuid())) {
        continue;
      }
      try {
        removeOrphanedExportConfigs(collector, byUuid, needed);
        reconciledCollectors.add(collector.getUuid());
      } catch (Exception e) {
        log.warn("Failed to reconcile export configs on collector {}", collector.getUuid(), e);
      }
    }

    // Kept apart from the collectors' errors: YBM refusing a universe has no bearing on whether the
    // collectors hold the current key, which is what revoking the old ones waits on.
    Map<UUID, String> registrationErrors = new HashMap<>();
    try {
      aeonUniverseRegistrar.sync(integrations, universes, registrationErrors);
    } catch (Exception e) {
      // Nor on revoking retired keys or finishing deletes below.
      log.warn("Failed to sync the universes registered through Aeon integrations", e);
      for (AeonIntegration integration : integrations) {
        registrationErrors.putIfAbsent(
            integration.getUuid(),
            "Could not sync its universes with YugabyteDB Aeon: " + e.getMessage());
      }
    }

    for (AeonIntegration integration : integrations) {
      UUID uuid = integration.getUuid();
      try {
        if (integration.isDeleting()) {
          aeonIntegrationService.finishDelete(integration, collectors);
          lastSynced.keySet().removeIf(key -> key.destinationUuid().equals(uuid));
          continue;
        }
        // The universes' own collectors get the current key and interval through a task, which
        // later ticks see finished.
        aeonPipelineRefresher.refresh(integration);
        // No failed push this tick means every collector using the integration has its current
        // key. Once the universes' own collectors have it too, the older ones can go.
        if (!destinationErrors.containsKey(uuid)
            && aeonPipelineRefresher.universesBehindOnKey(integration).isEmpty()) {
          aeonIntegrationService.revokeRetiredKeys(integration);
        }
      } catch (Exception e) {
        log.warn("Failed to bring Aeon integration {} up to date", uuid, e);
        destinationErrors.putIfAbsent(uuid, AeonIntegrationService.describe(e, integration));
      }
      aeonIntegrationService.reportStatus(
          integration, destinationErrors.getOrDefault(uuid, registrationErrors.get(uuid)));
    }
  }

  /**
   * Drops export configs this YBA put on the collector and no longer needs.
   *
   * <p>Only ids that match one of this customer's endpoints or integrations are touched: a Perf
   * Advisor operator can add an export config of their own through the PA UI, and sync must not
   * treat that as garbage.
   */
  private void removeOrphanedExportConfigs(
      PACollector collector, Map<UUID, Destination> knownDestinations, Set<UUID> needed) {
    perfAdvisorService.listExportConfigs(collector).stream()
        .map(PerfAdvisorClient.ExportConfig::getId)
        .filter(id -> knownDestinations.containsKey(id) && !needed.contains(id))
        .forEach(
            id -> {
              log.info(
                  "Removing unused export config {} from collector {}", id, collector.getUuid());
              knownDestinations.get(id).removeIfUnused().accept(collector);
              lastSynced.remove(new CollectorDestination(collector.getUuid(), id));
            });
  }
}
