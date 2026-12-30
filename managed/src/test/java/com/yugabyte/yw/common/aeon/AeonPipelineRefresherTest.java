// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.common.aeon;

import static org.hamcrest.MatcherAssert.assertThat;
import static org.hamcrest.Matchers.equalTo;
import static org.mockito.ArgumentMatchers.any;
import static org.mockito.ArgumentMatchers.eq;
import static org.mockito.Mockito.never;
import static org.mockito.Mockito.times;
import static org.mockito.Mockito.verify;
import static org.mockito.Mockito.when;

import com.yugabyte.yw.commissioner.Common.CloudType;
import com.yugabyte.yw.commissioner.tasks.RegisterUniverseWithPACollector;
import com.yugabyte.yw.common.ApiUtils;
import com.yugabyte.yw.common.FakeDBApplication;
import com.yugabyte.yw.common.KubernetesUtil;
import com.yugabyte.yw.common.ModelFactory;
import com.yugabyte.yw.common.pa.PaRegistrationMode;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams.UserIntent;
import com.yugabyte.yw.models.AeonIntegration;
import com.yugabyte.yw.models.Customer;
import com.yugabyte.yw.models.CustomerTask;
import com.yugabyte.yw.models.TaskInfo;
import com.yugabyte.yw.models.Universe;
import com.yugabyte.yw.models.helpers.NodeDetails.NodeState;
import com.yugabyte.yw.models.helpers.TaskType;
import com.yugabyte.yw.models.helpers.aeon.AeonIngestKey;
import java.util.ArrayList;
import java.util.Date;
import java.util.List;
import java.util.UUID;
import org.junit.Before;
import org.junit.Test;
import org.mockito.ArgumentCaptor;
import play.libs.Json;

public class AeonPipelineRefresherTest extends FakeDBApplication {

  private Customer customer;
  private AeonIntegration integration;
  private UUID currentKey;
  private UUID collectorUuid;
  private AeonPipelineRefresher refresher;

  @Before
  public void setUp() {
    customer = ModelFactory.testCustomer();
    // The task history row references the task, so the submitted task needs one.
    when(mockCommissioner.submit(any(), any()))
        .thenAnswer(
            i -> {
              TaskInfo taskInfo = new TaskInfo(TaskType.RegisterUniverseWithPACollector, null);
              taskInfo.setTaskParams(Json.newObject());
              taskInfo.setOwner("");
              taskInfo.setUuid(UUID.randomUUID());
              taskInfo.save();
              return taskInfo.getUuid();
            });
    refresher = app.injector().instanceOf(AeonPipelineRefresher.class);

    Date now = new Date();
    currentKey = UUID.randomUUID();
    integration = new AeonIntegration();
    integration.setUuid(UUID.randomUUID());
    integration.setCustomerUUID(customer.getUuid());
    integration.setName("aeon-prod");
    integration.setYbmUrl("https://cloud.example.com");
    integration.setIngestUrl("https://ingest.cloud.example.com");
    integration.setServiceKey("service-key");
    integration.setMetricsScrapeIntervalSec(15);
    integration.setYbmAccountId(UUID.randomUUID());
    integration.setYbmProjectId(UUID.randomUUID());
    integration.setYbmIntegrationId(UUID.randomUUID());
    integration.setCreateTime(now);
    integration.setUpdateTime(now);
    integration.setIngestKeys(
        new ArrayList<>(
            List.of(
                new AeonIngestKey()
                    .setId(currentKey)
                    .setToken("ingest-token")
                    .setCreateTime(now)
                    .setExpiryTime(new Date(now.getTime() + 86_400_000L)))));
    integration.save();
    collectorUuid = UUID.randomUUID();
  }

  /** A VM universe sending to the integration, whose nodes were given this key and interval. */
  private Universe universe(UUID keyOnNodes, Integer intervalOnNodes) {
    Universe universe = ModelFactory.createUniverse("u-" + UUID.randomUUID(), customer.getId());
    Universe.saveDetails(universe.getUniverseUUID(), ApiUtils.mockUniverseUpdater());
    return Universe.saveDetails(
        universe.getUniverseUUID(),
        u -> {
          u.getUniverseDetails().updateInProgress = false;
          u.getUniverseDetails().setPaCollectorUuid(collectorUuid);
          u.getUniverseDetails().setAeonIntegrationUuid(integration.getUuid());
          u.getUniverseDetails().setAeonIngestKeyId(keyOnNodes);
          u.getUniverseDetails().setPaMetricsScrapeIntervalSec(intervalOnNodes);
        });
  }

  @Test
  public void aUniverseUpToDateIsLeftAlone() {
    universe(currentKey, 15);

    refresher.refresh(integration);

    verify(mockCommissioner, never()).submit(any(), any());
  }

  @Test
  public void aRotatedKeyIsWrittenToTheNodes() {
    Universe universe = universe(UUID.randomUUID(), 15);

    refresher.refresh(integration);

    ArgumentCaptor<RegisterUniverseWithPACollector.Params> params =
        ArgumentCaptor.forClass(RegisterUniverseWithPACollector.Params.class);
    verify(mockCommissioner).submit(eq(TaskType.RegisterUniverseWithPACollector), params.capture());
    assertThat(params.getValue().getUniverseUUID(), equalTo(universe.getUniverseUUID()));
    assertThat(params.getValue().paCollectorUuid, equalTo(collectorUuid));
    assertThat(params.getValue().mode, equalTo(PaRegistrationMode.ONLINE));
    assertThat(params.getValue().aeonIntegrationUuid, equalTo(integration.getUuid()));
    assertThat(taskName(universe), equalTo("Rotate Aeon Ingest Key For"));
  }

  @Test
  public void aChangedIntervalIsWrittenToTheNodes() {
    Universe universe = universe(currentKey, 30);

    refresher.refresh(integration);

    verify(mockCommissioner).submit(eq(TaskType.RegisterUniverseWithPACollector), any());
    assertThat(taskName(universe), equalTo("Update Aeon Metrics Scrape Interval For"));
  }

  private static String taskName(Universe universe) {
    return CustomerTask.findIncompleteByTargetUUID(universe.getUniverseUUID()).stream()
        .map(CustomerTask::getCustomTypeName)
        .findFirst()
        .orElse(null);
  }

  /** The same universe on K8s, at a DB version whose chart mounts the collector Secret. */
  private Universe k8sUniverse(UUID keyOnPods, Integer intervalOnPods) {
    Universe universe = universe(keyOnPods, intervalOnPods);
    return Universe.saveDetails(
        universe.getUniverseUUID(),
        u -> {
          UserIntent userIntent = u.getUniverseDetails().getPrimaryCluster().userIntent;
          userIntent.providerType = CloudType.kubernetes;
          userIntent.ybSoftwareVersion = KubernetesUtil.MIN_VERSION_OTEL_SECRET_FILES_PREVIEW;
        });
  }

  @Test
  public void aRotatedKeyIsWrittenToTheK8sSecretWithoutARestart() {
    Universe universe = k8sUniverse(UUID.randomUUID(), 15);

    refresher.refresh(integration);

    verify(mockCommissioner).submit(eq(TaskType.KubernetesUpdateAeonIngestKey), any());
    assertThat(taskName(universe), equalTo("Rotate Aeon Ingest Key For"));
  }

  // A K8s pod takes a new interval only when it restarts, which the refresher does not cause.
  @Test
  public void aChangedIntervalIsLeftForTheK8sPodsNextRestart() {
    k8sUniverse(currentKey, 30);

    refresher.refresh(integration);

    verify(mockCommissioner, never()).submit(any(), any());
  }

  // Once submitted, the task gets time to finish before the next tick submits another.
  @Test
  public void aRefreshIsNotSubmittedAgainWhileTheFirstHasTime() {
    universe(UUID.randomUUID(), 15);

    refresher.refresh(integration);
    refresher.refresh(integration);

    verify(mockCommissioner, times(1)).submit(any(), any());
  }

  @Test
  public void aUniverseBusyWithAnotherTaskIsLeftForALaterTick() {
    Universe universe = universe(UUID.randomUUID(), 15);
    Universe.saveDetails(
        universe.getUniverseUUID(), u -> u.getUniverseDetails().updateInProgress = true);

    refresher.refresh(integration);

    verify(mockCommissioner, never()).submit(any(), any());
  }

  // A paused universe's nodes get the current key and interval when they are next written.
  @Test
  public void aUniverseWithoutLiveNodesIsLeftAlone() {
    Universe universe = universe(UUID.randomUUID(), 15);
    Universe.saveDetails(
        universe.getUniverseUUID(),
        u -> u.getUniverseDetails().nodeDetailsSet.forEach(n -> n.state = NodeState.Stopped));

    refresher.refresh(integration);

    verify(mockCommissioner, never()).submit(any(), any());
  }

  @Test
  public void nothingIsRefreshedWhileYbaCollectsNoMetricsFromTheUniverse() {
    Universe universe = universe(UUID.randomUUID(), 15);
    mutableConfigFactory.forUniverse(universe).setValue("yb.metrics.collection_level", "off");

    refresher.refresh(integration);

    verify(mockCommissioner, never()).submit(any(), any());
  }
}
