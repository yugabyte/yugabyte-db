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
package org.yb.client;

import static org.mockito.ArgumentMatchers.any;
import static org.mockito.ArgumentMatchers.same;
import static org.mockito.Mockito.mock;
import static org.mockito.Mockito.never;
import static org.mockito.Mockito.times;
import static org.mockito.Mockito.verify;
import static org.yb.AssertionWrappers.assertEquals;
import static org.yb.AssertionWrappers.assertNull;
import static org.yb.AssertionWrappers.assertTrue;

import org.junit.Before;
import org.junit.Test;
import org.junit.runner.RunWith;
import org.yb.WireProtocol.AppStatusPB;
import org.yb.YBTestRunner;
import org.yb.cdc.CdcService.CDCErrorPB;

@RunWith(value = YBTestRunner.class)
public class TestTabletClientCDCErrorDispatch {

  private static final CDCErrorPB CHECKPOINT_TOO_OLD = CDCErrorPB.newBuilder()
      .setCode(CDCErrorPB.Code.CHECKPOINT_TOO_OLD)
      .setStatus(AppStatusPB.newBuilder()
          .setCode(AppStatusPB.ErrorCode.NOT_FOUND)
          .setMessage("The logs from index 12 have been garbage collected"))
      .build();

  private AsyncYBClient asyncClient;
  private TabletClient tabletClient;

  @Before
  public void setUp() {
    asyncClient = mock(AsyncYBClient.class);
    tabletClient = new TabletClient(asyncClient, "ts-uuid");
  }

  private static GetChangesRequest getChanges(long term, long index) {
    return new GetChangesRequest(
        null, "stream-id", "tablet-id", term, index, new byte[]{}, 0, 0L, false);
  }

  private void assertCheckpointTooOld(Exception ex) {
    assertTrue("Expected CDCErrorException, got " + ex, ex instanceof CDCErrorException);
    assertEquals(CDCErrorPB.Code.CHECKPOINT_TOO_OLD,
        ((CDCErrorException) ex).getCDCError().getCode());
  }

  private void verifyNoTabletRetry() {
    verify(asyncClient, never()).handleTabletNotFound(any(), any(), any());
    verify(asyncClient, never()).handleNotLeader(any(), any(), any());
  }

  @Test(timeout = 30000)
  public void testCheckpointTooOldFromCheckpointIsReturned() {
    GetChangesRequest rpc = getChanges(1, 12);
    assertCheckpointTooOld(tabletClient.dispatchCDCErrorOrReturnException(rpc, CHECKPOINT_TOO_OLD));
    verify(asyncClient, never()).handleRetryableError(any(), any(), any());
    verifyNoTabletRetry();
  }

  @Test(timeout = 30000)
  public void testCheckpointTooOldFromZeroIsRetriedOnce() {
    GetChangesRequest rpc = getChanges(0, 0);
    assertNull(tabletClient.dispatchCDCErrorOrReturnException(rpc, CHECKPOINT_TOO_OLD));
    verify(asyncClient, times(1)).handleRetryableError(same(rpc), any(), same(tabletClient));

    assertCheckpointTooOld(tabletClient.dispatchCDCErrorOrReturnException(rpc, CHECKPOINT_TOO_OLD));
    verify(asyncClient, times(1)).handleRetryableError(any(), any(), any());
    verifyNoTabletRetry();
  }
}
