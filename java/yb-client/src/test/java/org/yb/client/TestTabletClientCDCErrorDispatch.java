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
import static org.mockito.Mockito.mock;
import static org.mockito.Mockito.never;
import static org.mockito.Mockito.reset;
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

  private AsyncYBClient asyncClient;
  private TabletClient tabletClient;
  private YRpc<?> rpc;

  @Before
  public void setUp() {
    asyncClient = mock(AsyncYBClient.class);
    tabletClient = new TabletClient(asyncClient, "ts-uuid");
    rpc = mock(YRpc.class);
  }

  private static CDCErrorPB notFound(CDCErrorPB.Code cdcCode) {
    CDCErrorPB.Builder builder = CDCErrorPB.newBuilder()
        .setStatus(AppStatusPB.newBuilder()
            .setCode(AppStatusPB.ErrorCode.NOT_FOUND)
            .setMessage("not found"));
    if (cdcCode != null) {
      builder.setCode(cdcCode);
    }
    return builder.build();
  }

  private void verifyNoRetry() {
    verify(asyncClient, never()).handleTabletNotFound(any(), any(), any());
    verify(asyncClient, never()).handleNotLeader(any(), any(), any());
    verify(asyncClient, never()).handleRetryableError(any(), any(), any());
  }

  // Permanent errors that the tserver sends with a NOT_FOUND status must reach the caller with
  // their CDC code instead of being retried as a moved tablet until the operation timeout.
  @Test(timeout = 30000)
  public void testNotFoundWithSpecificCodeIsReturned() {
    CDCErrorPB.Code[] permanentCodes = {
        CDCErrorPB.Code.CHECKPOINT_TOO_OLD,  // WAL already GC'd
        CDCErrorPB.Code.TABLE_NOT_FOUND,     // table not in stream, or dropped
        CDCErrorPB.Code.INVALID_REQUEST,     // stream deleted (tablet-in-stream check)
        CDCErrorPB.Code.INTERNAL_ERROR,      // stream deleted (stream metadata reload)
    };
    for (CDCErrorPB.Code cdcCode : permanentCodes) {
      reset(asyncClient);
      Exception ex = tabletClient.dispatchCDCErrorOrReturnException(rpc, notFound(cdcCode));
      assertTrue("Expected CDCErrorException for " + cdcCode, ex instanceof CDCErrorException);
      CDCErrorPB returned = ((CDCErrorException) ex).getCDCError();
      assertEquals("CDC code for " + cdcCode, cdcCode, returned.getCode());
      assertEquals("AppStatus for " + cdcCode,
          AppStatusPB.ErrorCode.NOT_FOUND, returned.getStatus().getCode());
      verifyNoRetry();
    }
  }

  @Test(timeout = 30000)
  public void testTabletNotFoundIsRetried() {
    assertNull(tabletClient.dispatchCDCErrorOrReturnException(
        rpc, notFound(CDCErrorPB.Code.TABLET_NOT_FOUND)));
    verify(asyncClient).handleTabletNotFound(any(), any(), any());
  }

  // A NOT_FOUND without a specific CDC code stays retryable: the WAL segment footer race during
  // rollover arrives this way and succeeds on retry.
  @Test(timeout = 30000)
  public void testNotFoundWithoutSpecificCodeIsRetried() {
    assertNull(tabletClient.dispatchCDCErrorOrReturnException(
        rpc, notFound(CDCErrorPB.Code.UNKNOWN_ERROR)));
    verify(asyncClient).handleTabletNotFound(any(), any(), any());

    // SetCDCCheckpoint leaves the code unset, which reads as the proto default UNKNOWN_ERROR.
    reset(asyncClient);
    assertNull(tabletClient.dispatchCDCErrorOrReturnException(rpc, notFound(null)));
    verify(asyncClient).handleTabletNotFound(any(), any(), any());
  }
}
