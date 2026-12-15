// Copyright (c) YugabyteDB, Inc.
//
// Licensed under the Apache License, Version 2.0 (the "License"); you may not use this file except
// in compliance with the License.  You may obtain a copy of the License at
//
// http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software distributed under the License
// is distributed on an "AS IS" BASIS, WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express
// or implied.  See the License for the specific language governing permissions and limitations
// under the License.
//

package org.yb.cdc;

import com.google.common.net.HostAndPort;
import org.junit.Before;
import org.junit.Ignore;
import org.junit.Test;
import org.junit.runner.RunWith;
import org.slf4j.Logger;
import org.slf4j.LoggerFactory;
import org.yb.cdc.common.CDCBaseClass;
import org.yb.cdc.util.CDCSubscriber;
import org.yb.client.*;
import org.yb.YBTestRunner;

import java.util.ArrayList;
import java.util.List;

import static org.yb.AssertionWrappers.*;

@RunWith(value = YBTestRunner.class)
public class TestGetChanges extends CDCBaseClass {
  private final static Logger LOG = LoggerFactory.getLogger(TestGetChanges.class);

  @Before
  public void setUp() throws Exception {
    statement = connection.createStatement();
    statement.execute("drop table if exists test;");
    statement.execute("create table test (a int primary key, b int, c numeric);");
  }

  @Ignore("this test passes if you would provide 127.0.0.1:7100 to CDCSubscriber()")
  @Test
  public void testGettingChangesWithNegativeIndex() {
    try {
      // This test passes if you would provide 127.0.0.1:7100 to CDCSubscriber()
      // The behaviour is flaky, so the test is disabled.
      CDCSubscriber testSubscriber = new CDCSubscriber(getMasterAddresses());
      YBClient myClient = testSubscriber.getSyncClient();
      assertNotNull(myClient);

      // The below table would only be for the table yugabyte.test
      YBTable table = testSubscriber.getTable();
      assertNotNull(table);

      CreateCDCStreamResponse resp =
        myClient.createCDCStream(table, "yugabyte", "proto", "explicit");

      assertNotNull(resp);

      // Dummy insert.
      int res = statement.executeUpdate("insert into test values (1, 2, 20.34);");
      assertEquals(1, res);

      String dbStreamId = resp.getStreamId();

      List<LocatedTablet> locatedTablets = table.getTabletsLocations(30000);
      List<String> tabletIds = new ArrayList<>();

      for (LocatedTablet tablet : locatedTablets) {
        String tabletId = new String(tablet.getTabletId());
        tabletIds.add(tabletId);
      }

      boolean exceptionThrown = false;
      for (String tabletId : tabletIds) {
        // An exception would be thrown for an index less than 0.
        try {
          GetChangesResponse changesResponse =
            myClient.getChangesCDCSDK(
              table, dbStreamId, tabletId, 0, -1, new byte[]{}, 0, 0L, false);
        } catch (Exception e) {
          exceptionThrown = true;
          break;
        }
      }
      assertTrue(exceptionThrown);
    } catch (Exception e) {
      LOG.error("Test to verify failure on requesting changes from a negative index failed", e);
      fail();
    }
  }

  private int nextKey = 0;

  private void insertRows(int count) throws Exception {
    for (int i = 0; i < count; ++i, ++nextKey) {
      statement.execute(
          String.format("insert into test values (%d, repeat('x', 2000));", nextKey));
    }
  }

  // GetChanges from a checkpoint whose WAL has been GC'd must throw CHECKPOINT_TOO_OLD on the first
  // response, not retry it as tablet-not-found until the operation timeout.
  @Test
  public void testGetChangesReturnsCheckpointTooOld() throws Exception {
    HostAndPort tserver = getTserverHostAndPort();
    setServerFlag(tserver, "log_segment_size_bytes", "65536");
    setServerFlag(tserver, "enable_log_retention_by_op_idx", "false");
    setServerFlag(tserver, "TEST_disable_wal_retention_time", "true");
    setServerFlag(tserver, "retryable_request_timeout_secs", "10");
    markClusterNeedsRecreation();
    statement.execute("drop table test;");
    statement.execute("create table test (a int primary key, b text);");

    CDCSubscriber subscriber = new CDCSubscriber(getMasterAddresses());
    YBClient client = subscriber.getSyncClient();
    YBTable table = subscriber.getTable();
    String streamId =
        client.createCDCStream(table, "yugabyte", "proto", "explicit").getStreamId();
    String tabletId = new String(table.getTabletsLocations(30000).get(0).getTabletId());
    client.commitCheckpoint(table, streamId, tabletId, 0, 0, true);

    insertRows(10);
    GetChangesResponse first = client.getChangesCDCSDK(
        table, streamId, tabletId, 0, 0, new byte[]{}, 0, 0L, false);
    final long term = first.getTerm();
    final long index = first.getIndex();
    assertGreaterThan(index, 0L);
    LOG.info("Holding checkpoint at {}.{}", term, index);

    TestUtils.waitFor(() -> {
      insertRows(100);
      client.flushTable(table.getTableId());
      try {
        client.getChangesCDCSDK(
            table, streamId, tabletId, term, index, new byte[]{}, 0, 0L, false);
        return false;
      } catch (CDCErrorException e) {
        LOG.info("GetChanges failed as expected", e);
        assertEquals(CdcService.CDCErrorPB.Code.CHECKPOINT_TOO_OLD, e.getCDCError().getCode());
        return true;
      }
    }, 120000);

    // Without from_cdc_sdk_checkpoint the stored checkpoint (0.0) applies, so the tserver starts
    // at its oldest remaining WAL op and the read still works after GC.
    GetChangesResponse fromOldest =
        client.getChangesCDCSDK(table, streamId, tabletId, 0, 0, new byte[]{}, 0, 0L, false);
    assertGreaterThan(fromOldest.getIndex(), index);

    // With the GC'd checkpoint stored, the same request must fail instead of retrying until the
    // operation timeout.
    client.commitCheckpoint(table, streamId, tabletId, term, index, false);
    try {
      client.getChangesCDCSDK(table, streamId, tabletId, 0, 0, new byte[]{}, 0, 0L, false);
      fail("GetChanges from a GC'd stored checkpoint should fail");
    } catch (CDCErrorException e) {
      assertEquals(CdcService.CDCErrorPB.Code.CHECKPOINT_TOO_OLD, e.getCDCError().getCode());
    }
  }
}
