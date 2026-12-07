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

import static org.yb.AssertionWrappers.*;

import java.util.Map;

import org.junit.Before;
import org.junit.Test;
import org.junit.runner.RunWith;
import org.slf4j.Logger;
import org.slf4j.LoggerFactory;
import org.yb.YBTestRunner;
import org.yb.cdc.common.CDCBaseClass;
import org.yb.cdc.util.CDCSubscriber;
import org.yb.client.CDCErrorException;
import org.yb.client.GetChangesResponse;
import org.yb.client.TestUtils;
import org.yb.client.YBClient;
import org.yb.client.YBTable;

@RunWith(value = YBTestRunner.class)
public class TestGetChangesCheckpointTooOld extends CDCBaseClass {
  private static final Logger LOG = LoggerFactory.getLogger(TestGetChangesCheckpointTooOld.class);

  private int nextKey = 0;

  @Override
  protected Map<String, String> getTServerFlags() {
    Map<String, String> flagMap = super.getTServerFlags();
    // Let log GC drop flushed WAL segments behind the stream's checkpoint: small segments, and no
    // retention for the CDC checkpoint, segment age, or retryable requests. Keep the default
    // log_min_segments_to_retain (2): with 1, GC can leave no closed segment, the log index is not
    // GC'd, and reads hit an untagged NotFound for the deleted segment instead.
    flagMap.put("log_segment_size_bytes", "65536");
    flagMap.put("enable_log_retention_by_op_idx", "false");
    flagMap.put("TEST_disable_wal_retention_time", "true");
    flagMap.put("retryable_request_timeout_secs", "10");
    flagMap.put("cdcsdk_wal_reads_deadline_buffer_secs", "0");
    return flagMap;
  }

  @Before
  public void setUp() throws Exception {
    super.setUp();
    statement = connection.createStatement();
    statement.execute("drop table if exists test;");
    statement.execute("create table test (a int primary key, b text);");
  }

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

    // Without a from-checkpoint the stored checkpoint (0.0) applies, so the tserver starts at its
    // oldest remaining WAL op and the read still works after GC.
    GetChangesResponse fromOldest =
        client.getChangesCDCSDK(table, streamId, tabletId, 0, 0, new byte[]{}, 0, 0L, false);
    assertGreaterThan(fromOldest.getIndex(), index);

    // With the GC'd checkpoint stored, the same request must fail after its one retry instead of
    // retrying until the operation timeout.
    client.commitCheckpoint(table, streamId, tabletId, term, index, false);
    try {
      client.getChangesCDCSDK(table, streamId, tabletId, 0, 0, new byte[]{}, 0, 0L, false);
      fail("GetChanges from a GC'd stored checkpoint should fail");
    } catch (CDCErrorException e) {
      assertEquals(CdcService.CDCErrorPB.Code.CHECKPOINT_TOO_OLD, e.getCDCError().getCode());
    }
  }
}
