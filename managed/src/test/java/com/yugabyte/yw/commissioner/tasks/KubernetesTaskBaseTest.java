// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.commissioner.tasks;

import static org.junit.Assert.assertEquals;
import static org.mockito.Mockito.CALLS_REAL_METHODS;
import static org.mockito.Mockito.mock;

import com.yugabyte.yw.commissioner.tasks.UniverseTaskBase.ServerType;
import com.yugabyte.yw.common.KubernetesUtil;
import com.yugabyte.yw.models.helpers.NodeDetails;
import com.yugabyte.yw.models.helpers.PlacementInfo;
import com.yugabyte.yw.models.helpers.PlacementInfo.PlacementAZ;
import com.yugabyte.yw.models.helpers.PlacementInfo.PlacementCloud;
import com.yugabyte.yw.models.helpers.PlacementInfo.PlacementRegion;
import java.util.ArrayList;
import java.util.HashMap;
import java.util.List;
import java.util.Map;
import java.util.UUID;
import junitparams.JUnitParamsRunner;
import junitparams.Parameters;
import org.junit.Rule;
import org.junit.Test;
import org.junit.runner.RunWith;
import org.mockito.InjectMocks;
import org.mockito.junit.MockitoJUnit;
import org.mockito.junit.MockitoRule;

@RunWith(JUnitParamsRunner.class)
public class KubernetesTaskBaseTest {

  @Rule public MockitoRule rule = MockitoJUnit.rule();

  @InjectMocks
  KubernetesTaskBase kubernetesTaskBase = mock(KubernetesTaskBase.class, CALLS_REAL_METHODS);

  @Test
  @Parameters({
    "yb-master-1, master, false",
    "yb-tserver-1_az-1, tserver, true",
  })
  public void testGetK8sNodeName(String podName, String server, boolean isMultiAz) {
    ServerType serverType = server.equals("master") ? ServerType.MASTER : ServerType.TSERVER;
    NodeDetails node =
        KubernetesUtil.getKubernetesNodeName(1, "az-1", serverType, isMultiAz, false, 0);
    assertEquals(podName, node.nodeName);
  }

  @Test
  @Parameters({
    "yb-master-1, master, false, false, false",
    "ybdemo-universe-vyss-yb-tserver-1, tserver, false, true, false",
    "ybdemo-univer-rr-edve-yb-tserver-1, tserver, false, true, true",
    "yb-master-1, master, true, false, false",
    "ybdemo-univer-az-1-vjoo-yb-tserver-1, tserver, true, true, false",
    "ybdemo-univer-az-1rr-iciu-yb-tserver-1, tserver, true, true, true"
  })
  public void testGetPodName(
      String podName,
      String server,
      boolean isMultiAz,
      boolean newNamingStyle,
      boolean isReadOnlyCluster) {
    ServerType serverType = server.equals("master") ? ServerType.MASTER : ServerType.TSERVER;
    String pod =
        KubernetesUtil.getPodName(
            1,
            "az-1",
            serverType,
            "demo-universe",
            isMultiAz,
            newNamingStyle,
            "demo-universe",
            isReadOnlyCluster,
            0);
    assertEquals(podName, pod);
  }

  // Per AZ, one character each: preferred (1/0), leaderPreference rank, master count. The AZ at
  // index target is the one whose master would be rolled.
  @Test
  @Parameters({
    "000, 000, 111, 0, false", // no preferred zones
    "111, 000, 111, 0, false", // every zone preferred (the default)
    "100, 000, 111, 0, true", // the only master in the only preferred zone
    "100, 000, 111, 1, false", // a master outside the preferred zone
    "110, 000, 111, 0, false", // two preferred zones tie
    "100, 000, 211, 0, false", // a second master shares the preferred zone
    "100, 000, 101, 0, true", // a zone without masters does not count
    "000, 120, 111, 0, true", // ranked: rank 1 beats rank 2 and unranked
    "000, 120, 111, 1, false", // ranked: rank 2 is beaten by rank 1
    "000, 110, 111, 0, false", // ranked tie
    "111, 210, 111, 1, true", // ranks override the preferred flag
  })
  public void testIsOnlyMasterInBestLeaderZone(
      String preferred, String ranks, String masters, int target, boolean expected) {
    PlacementRegion region = new PlacementRegion();
    Map<UUID, Integer> masterCounts = new HashMap<>();
    List<UUID> azUUIDs = new ArrayList<>();
    for (int i = 0; i < preferred.length(); i++) {
      PlacementAZ az = new PlacementAZ();
      az.uuid = UUID.randomUUID();
      az.isAffinitized = preferred.charAt(i) == '1';
      az.leaderPreference = ranks.charAt(i) - '0';
      region.azList.add(az);
      masterCounts.put(az.uuid, masters.charAt(i) - '0');
      azUUIDs.add(az.uuid);
    }
    PlacementCloud cloud = new PlacementCloud();
    cloud.regionList.add(region);
    PlacementInfo placementInfo = new PlacementInfo();
    placementInfo.cloudList.add(cloud);
    assertEquals(
        expected,
        KubernetesTaskBase.isOnlyMasterInBestLeaderZone(
            placementInfo, masterCounts, azUUIDs.get(target)));
  }
}
