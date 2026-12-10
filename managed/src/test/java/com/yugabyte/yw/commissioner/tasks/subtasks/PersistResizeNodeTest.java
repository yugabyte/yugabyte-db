// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.commissioner.tasks.subtasks;

import static org.junit.Assert.assertEquals;

import com.yugabyte.yw.commissioner.AbstractTaskBase;
import com.yugabyte.yw.commissioner.Common.CloudType;
import com.yugabyte.yw.commissioner.tasks.UniverseTaskBase.ServerType;
import com.yugabyte.yw.common.FakeDBApplication;
import com.yugabyte.yw.common.ModelFactory;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams.PerProcessDetails;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams.UserIntent;
import com.yugabyte.yw.forms.UniverseDefinitionTaskParams.UserIntentOverrides;
import com.yugabyte.yw.models.Customer;
import com.yugabyte.yw.models.Universe;
import com.yugabyte.yw.models.helpers.DeviceInfo;
import com.yugabyte.yw.models.helpers.PlacementInfo;
import java.util.HashMap;
import java.util.Map;
import java.util.UUID;
import org.junit.Before;
import org.junit.Test;

public class PersistResizeNodeTest extends FakeDBApplication {
  private static final String STORAGE_CLASS = "standard";

  private Universe universe;
  private UUID clusterUUID;

  @Before
  public void setUp() {
    Customer customer = ModelFactory.testCustomer();
    universe = ModelFactory.createUniverse("test-universe", customer.getId(), CloudType.kubernetes);
    universe =
        Universe.saveDetails(
            universe.getUniverseUUID(),
            u -> {
              var details = u.getUniverseDetails();
              details.getPrimaryCluster().userIntent = userIntent(50, 50, "small");
              details.getPrimaryCluster().placementInfo = new PlacementInfo();
              u.setUniverseDetails(details);
            });
    clusterUUID = universe.getUniverseDetails().getPrimaryCluster().uuid;
  }

  // A universe created through the v2 API, as the new UI does, keeps each process's disk in
  // userIntentOverrides.perProcess too.
  private UserIntent userIntent(int tserverSize, int masterSize, String masterInstanceType) {
    UserIntent intent = new UserIntent();
    intent.universeName = "test-universe";
    intent.providerType = CloudType.kubernetes;
    intent.provider = UUID.randomUUID().toString();
    intent.instanceType = "small";
    intent.dedicatedNodes = true;
    intent.deviceInfo = deviceInfo(tserverSize);
    intent.masterDeviceInfo = deviceInfo(masterSize);
    Map<ServerType, PerProcessDetails> perProcess = new HashMap<>();
    PerProcessDetails master = new PerProcessDetails();
    master.setInstanceType(masterInstanceType);
    master.setDeviceInfo(deviceInfo(masterSize));
    perProcess.put(ServerType.MASTER, master);
    PerProcessDetails tserver = new PerProcessDetails();
    tserver.setDeviceInfo(deviceInfo(tserverSize));
    perProcess.put(ServerType.TSERVER, tserver);
    UserIntentOverrides overrides = new UserIntentOverrides();
    overrides.setPerProcess(perProcess);
    intent.setUserIntentOverrides(overrides);
    return intent;
  }

  private static DeviceInfo deviceInfo(int volumeSize) {
    DeviceInfo deviceInfo = new DeviceInfo();
    deviceInfo.volumeSize = volumeSize;
    deviceInfo.numVolumes = 1;
    deviceInfo.storageClass = STORAGE_CLASS;
    return deviceInfo;
  }

  private void runTask(UserIntent newUserIntent, boolean onlyPersistDeviceInfo) {
    PersistResizeNode.Params params = new PersistResizeNode.Params();
    params.setUniverseUUID(universe.getUniverseUUID());
    params.clusterUUID = clusterUUID;
    params.newUserIntent = newUserIntent;
    params.onlyPersistDeviceInfo = onlyPersistDeviceInfo;
    PersistResizeNode task = AbstractTaskBase.createTask(PersistResizeNode.class);
    task.initialize(params);
    task.run();
  }

  @Test
  public void testDiskOnlyResizePersistsPerProcessDeviceInfo() {
    runTask(userIntent(70, 60, "large"), true /* onlyPersistDeviceInfo */);

    UserIntent stored =
        Universe.getOrBadRequest(universe.getUniverseUUID())
            .getUniverseDetails()
            .getPrimaryCluster()
            .userIntent;
    UUID azUUID = UUID.randomUUID();
    assertEquals(60, (int) stored.evaluateDeviceInfoForAz(azUUID, ServerType.MASTER).volumeSize);
    assertEquals(70, (int) stored.evaluateDeviceInfoForAz(azUUID, ServerType.TSERVER).volumeSize);
    PerProcessDetails master =
        stored.getUserIntentOverrides().getPerProcess().get(ServerType.MASTER);
    assertEquals(STORAGE_CLASS, master.getDeviceInfo().storageClass);
    // A disk-only persist must not apply the rest of the edit.
    assertEquals("small", master.getInstanceType());
  }
}
