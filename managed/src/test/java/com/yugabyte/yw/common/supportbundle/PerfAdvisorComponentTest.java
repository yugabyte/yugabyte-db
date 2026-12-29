// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.common.supportbundle;

import static org.hamcrest.MatcherAssert.assertThat;
import static org.hamcrest.Matchers.anEmptyMap;
import static org.mockito.ArgumentMatchers.any;
import static org.mockito.Mockito.mock;
import static org.mockito.Mockito.never;
import static org.mockito.Mockito.verify;
import static org.mockito.Mockito.when;

import com.yugabyte.yw.commissioner.tasks.params.SupportBundleTaskParams;
import com.yugabyte.yw.common.FakeDBApplication;
import com.yugabyte.yw.common.ModelFactory;
import com.yugabyte.yw.common.pa.PerfAdvisorClient;
import com.yugabyte.yw.common.pa.PerfAdvisorClient.CollectionMode;
import com.yugabyte.yw.common.pa.PerfAdvisorService;
import com.yugabyte.yw.forms.SupportBundleFormData;
import com.yugabyte.yw.models.Customer;
import com.yugabyte.yw.models.PACollector;
import com.yugabyte.yw.models.Universe;
import java.util.Date;
import java.util.UUID;
import org.junit.Before;
import org.junit.Rule;
import org.junit.Test;
import org.junit.rules.TemporaryFolder;

/** A universe whose collector stores nothing for it gets no PA dump in its support bundle. */
public class PerfAdvisorComponentTest extends FakeDBApplication {

  @Rule public TemporaryFolder bundleDir = new TemporaryFolder();

  private PerfAdvisorClient client;
  private PerfAdvisorService service;
  private PerfAdvisorComponent component;
  private Customer customer;
  private Universe universe;
  private SupportBundleFormData bundleData;

  @Before
  public void setUp() {
    client = mock(PerfAdvisorClient.class);
    service = mock(PerfAdvisorService.class);
    component = new PerfAdvisorComponent(client, service);

    customer = ModelFactory.testCustomer();
    UUID collectorUuid = UUID.randomUUID();
    universe = ModelFactory.createUniverse(customer.getId());
    universe =
        Universe.saveDetails(
            universe.getUniverseUUID(),
            u -> u.getUniverseDetails().setPaCollectorUuid(collectorUuid));
    PACollector collector = new PACollector();
    collector.setUuid(collectorUuid);
    collector.setCustomerUUID(customer.getUuid());
    when(service.getOrBadRequest(customer.getUuid(), collectorUuid)).thenReturn(collector);

    bundleData = new SupportBundleFormData();
    bundleData.paDumpStartDate = new Date(System.currentTimeMillis() - 3_600_000L);
    bundleData.paDumpEndDate = new Date();
  }

  @Test
  public void testOffUniverseHasNothingToEstimate() throws Exception {
    registeredAs(CollectionMode.OFF);

    assertThat(
        component.getFilesListWithSizes(customer, bundleData, universe, null, null, null),
        anEmptyMap());
    verify(client, never()).estimateSupportBundleSize(any(), any(), any(), any(), any());
  }

  @Test
  public void testOffUniverseSchedulesNoDump() throws Exception {
    registeredAs(CollectionMode.OFF);
    SupportBundleTaskParams params = new SupportBundleTaskParams();
    params.bundleData = bundleData;

    component.downloadComponent(params, customer, universe, bundleDir.getRoot().toPath(), null);

    verify(client, never()).scheduleSupportBundle(any(), any(), any(), any(), any());
  }

  private void registeredAs(CollectionMode mode) {
    when(service.getUniverseMetadata(any(), any()))
        .thenReturn(
            new PerfAdvisorClient.UniverseMetadata()
                .setId(universe.getUniverseUUID())
                .setCustomerId(customer.getUuid())
                .setCollectionMode(mode));
  }
}
