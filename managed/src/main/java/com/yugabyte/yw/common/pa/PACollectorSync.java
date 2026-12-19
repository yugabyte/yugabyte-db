package com.yugabyte.yw.common.pa;

import static com.yugabyte.yw.common.metrics.MetricService.buildMetricTemplate;

import com.google.common.collect.ImmutableList;
import com.yugabyte.yw.common.PlatformScheduler;
import com.yugabyte.yw.common.SwamperHelper;
import com.yugabyte.yw.common.Util;
import com.yugabyte.yw.common.config.CustomerConfKeys;
import com.yugabyte.yw.common.config.GlobalConfKeys;
import com.yugabyte.yw.common.config.RuntimeConfGetter;
import com.yugabyte.yw.common.config.impl.SettableRuntimeConfigFactory;
import com.yugabyte.yw.common.metrics.MetricService;
import com.yugabyte.yw.common.rbac.RoleBindingUtil;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams;
import com.yugabyte.yw.metrics.MetricUrlProvider;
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
import java.util.Date;
import java.util.HashSet;
import java.util.List;
import java.util.Map;
import java.util.Set;
import java.util.UUID;
import java.util.concurrent.ConcurrentHashMap;
import java.util.concurrent.TimeUnit;
import java.util.concurrent.atomic.AtomicBoolean;
import java.util.concurrent.locks.ReentrantLock;
import java.util.function.Function;
import java.util.stream.Collectors;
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
  private final RuntimeConfGetter confGetter;

  /**
   * What was last pushed to which collector, as the endpoint's {@code updateTime}. The collector
   * returns passwords masked, so comparing its copy field by field cannot tell a changed credential
   * from an unchanged one - and every push makes the collector dial the destination, so re-pushing
   * on every tick is not an option either. An empty map after a restart is what produces the one
   * full pass on boot.
   */
  private final Map<CollectorEndpoint, Date> lastSynced = new ConcurrentHashMap<>();

  /**
   * Collectors whose export configs have been reconciled since this process started. The boot pass
   * is what repairs drift left by a restore, a hand edit on the collector, or a push that failed
   * while YBA was down; afterwards removals are handled where they happen, on unregister.
   */
  private final Set<UUID> reconciledCollectors = ConcurrentHashMap.newKeySet();

  private record CollectorEndpoint(UUID collectorUuid, UUID endpointUuid) {}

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
   * OFF registrations still to delete since Advanced Metrics was turned off. Set at boot so a
   * removal cut short by a restart is finished.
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
      RuntimeConfGetter confGetter) {
    this.configFactory = configFactory;
    this.perfAdvisorService = perfAdvisorService;
    this.perfAdvisorClient = perfAdvisorClient;
    this.metricUrlProvider = metricUrlProvider;
    this.roleBindingUtil = roleBindingUtil;
    this.platformScheduler = platformScheduler;
    this.metricService = metricService;
    this.endpointService = endpointService;
    this.confGetter = confGetter;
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
    if (customers.isEmpty()) {
      return;
    }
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
      syncCustomers(customers);
    } finally {
      syncLock.unlock();
    }
  }

  private void syncCustomers(List<Customer> customers) {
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
    // Uses isLocalLeader() (not the switchover-aware HighAvailabilityConfig.isFollower())
    // so the post-promotion initialize() call from PlatformReplicationManager, which still
    // runs while isSwitchOverInProgress=true, sees the newly-promoted instance as a leader
    // and takes the leader path.
    boolean isFollower = HighAvailabilityConfig.get().map(c -> !c.isLocalLeader()).orElse(false);
    boolean advancedMetrics = confGetter.getGlobalConf(GlobalConfKeys.paAdvancedMetricsEnabled);
    // Cleared up front, so a flag change during this pass isn't lost; set again if a universe was
    // busy.
    boolean removeAdvancedMetrics =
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
        } else if (removeAdvancedMetrics && !removeAdvancedMetrics(customer)) {
          advancedMetricsRemovalPending.set(true);
        }
        metricService.setOkStatusMetric(
            buildMetricTemplate(PlatformMetrics.PA_EMBEDDED_COLLECTOR_INIT_STATUS, customer));
      } catch (Exception e) {
        if (removeAdvancedMetrics) {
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
   * PaRegistrationMode#OFF}, so Advanced Metrics works without collection. Not a task: nothing
   * about the universe changes. A universe a task holds is registered on the first tick after it.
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
        log.info("Registered universe {} with PA Collector for Advanced Metrics", universeUuid);
      } catch (Exception e) {
        log.warn(
            "Failed to register universe {} with PA Collector for Advanced Metrics: {}",
            universeUuid,
            e.getMessage());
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
   * scheduler's thread, retrying each tick until no universe is left behind a task. Run when
   * Advanced Metrics is turned off, which is also what to do before rolling YBA back to a version
   * that would read OFF universes as BASIC.
   */
  public void removeAdvancedMetricsNow() {
    advancedMetricsRemovalPending.set(true);
    syncNow();
  }

  /** Returns false if a universe was busy and has to wait for the next tick. */
  private boolean removeAdvancedMetrics(Customer customer) {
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
        done &= removeAdvancedMetrics(collector, metadata.getId());
      }
    }
    return done;
  }

  private boolean removeAdvancedMetrics(PACollector collector, UUID universeUuid) {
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
      log.info("Removed universe {} from PA Collector: Advanced Metrics is off", universeUuid);
      return true;
    } catch (Exception e) {
      log.warn("Failed to remove universe {} from PA Collector: {}", universeUuid, e.getMessage());
      return false;
    } finally {
      Universe.UNIVERSE_KEY_LOCK.releaseLock(universeUuid);
    }
  }

  /**
   * Brings each collector's export configs in line with the Perf Advisor Endpoints the universes
   * registered to it actually use.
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
    if (!confGetter.getConfForScope(customer, CustomerConfKeys.enablePaOnlineMode)) {
      return;
    }

    List<PerfAdvisorEndpoint> endpoints = endpointService.list(customer.getUuid());
    Map<UUID, PerfAdvisorEndpoint> byUuid =
        endpoints.stream()
            .collect(Collectors.toMap(PerfAdvisorEndpoint::getUuid, Function.identity()));

    Set<Universe> universes = Universe.getAllWithoutResources(customer);
    for (PACollector collector :
        perfAdvisorService.list(
            PACollectorFilter.builder().customerUuid(customer.getUuid()).build())) {
      Set<UUID> needed = new HashSet<>();
      for (Universe universe : universes) {
        UUID collectorUuid = universe.getUniverseDetails().getPaCollectorUuid();
        UUID endpointUuid = universe.getUniverseDetails().getPaEndpointUuid();
        if (collector.getUuid().equals(collectorUuid) && endpointUuid != null) {
          needed.add(endpointUuid);
        }
      }

      for (UUID endpointUuid : needed) {
        PerfAdvisorEndpoint endpoint = byUuid.get(endpointUuid);
        if (endpoint == null) {
          log.warn(
              "Universe on collector {} references Perf Advisor Endpoint {}, which no longer"
                  + " exists",
              collector.getUuid(),
              endpointUuid);
          continue;
        }
        CollectorEndpoint key = new CollectorEndpoint(collector.getUuid(), endpointUuid);
        Date synced = lastSynced.get(key);
        if (synced != null && !endpoint.getUpdateTime().after(synced)) {
          continue;
        }
        try {
          endpointService.push(collector, endpoint);
          // Recorded only on success, so a failure is retried on the next tick.
          lastSynced.put(key, endpoint.getUpdateTime());
          log.info(
              "Synced Perf Advisor Endpoint {} to collector {}", endpointUuid, collector.getUuid());
        } catch (Exception e) {
          log.warn(
              "Failed to sync Perf Advisor Endpoint {} to collector {}",
              endpointUuid,
              collector.getUuid(),
              e);
        }
      }

      if (reconciledCollectors.contains(collector.getUuid())) {
        continue;
      }
      try {
        removeOrphanedExportConfigs(collector, byUuid.keySet(), needed);
        reconciledCollectors.add(collector.getUuid());
      } catch (Exception e) {
        log.warn("Failed to reconcile export configs on collector {}", collector.getUuid(), e);
      }
    }
  }

  /**
   * Drops export configs this YBA put on the collector and no longer needs.
   *
   * <p>Only ids that match one of this customer's endpoints are touched: a Perf Advisor operator
   * can add an export config of their own through the PA UI, and sync must not treat that as
   * garbage.
   */
  private void removeOrphanedExportConfigs(
      PACollector collector, Set<UUID> knownEndpoints, Set<UUID> needed) {
    perfAdvisorService.listExportConfigs(collector).stream()
        .map(PerfAdvisorClient.ExportConfig::getId)
        .filter(id -> knownEndpoints.contains(id) && !needed.contains(id))
        .forEach(
            id -> {
              log.info(
                  "Removing unused export config {} from collector {}", id, collector.getUuid());
              endpointService.removeIfUnused(collector, id);
              lastSynced.remove(new CollectorEndpoint(collector.getUuid(), id));
            });
  }
}
