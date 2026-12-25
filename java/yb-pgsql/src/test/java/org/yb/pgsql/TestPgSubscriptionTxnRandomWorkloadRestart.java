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
package org.yb.pgsql;

import java.util.Arrays;
import java.util.Collections;
import java.util.List;
import java.util.Random;

import org.junit.Test;
import org.junit.runner.RunWith;
import org.slf4j.Logger;
import org.slf4j.LoggerFactory;
import org.yb.YBParameterizedTestRunner;

/**
 * The random workload while the apply worker is killed every second or two.  Each new worker
 * resumes from the origin progress the last one committed, so a remote transaction is applied
 * exactly once however often the worker dies around it: the ledger catches a repeat, and the
 * other tables a loss.
 */
@RunWith(value = YBParameterizedTestRunner.class)
public class TestPgSubscriptionTxnRandomWorkloadRestart
    extends BasePgSubscriptionRandomWorkloadTest {
  private static final Logger LOG =
      LoggerFactory.getLogger(TestPgSubscriptionTxnRandomWorkloadRestart.class);

  /**
   * A known subscriber bug, TODO to fix: a worker killed during a COMMIT fails it with this
   * ERROR rather than exiting with FATAL, so the kill counts as an apply error (and would disable
   * the subscription under disable_on_error).  Only the commit of a batch of two or more remote
   * transactions exits without counting it.  With buffering on, each new worker's first
   * transaction is unbuffered, and a buffered transaction committed on its own takes the same
   * path.  Tracked as limitation 14 in the subscriber design doc; no issue yet.
   */
  private static final String KILLED_IN_COMMIT = "ERROR:  Shutdown connection";

  /** The worker's KILLED_IN_COMMIT lines from the tserver log. */
  private List<String> killedInCommit = Collections.emptyList();

  public TestPgSubscriptionTxnRandomWorkloadRestart(String replicaIdentity, String applyMode) {
    super(replicaIdentity, applyMode);
  }

  protected TestPgSubscriptionTxnRandomWorkloadRestart(
      boolean pgPublisher, String replicaIdentity, String applyMode) {
    super(pgPublisher, replicaIdentity, applyMode);
  }

  @Override
  protected List<String> extraPgConf() {
    // How soon the launcher starts a worker again: it retries after wal_retrieve_retry_interval
    // (default 5s), and finds the subscription's advisory lock free only at its next probe
    // (the base class sets 10s; 1s is the minimum).
    return Arrays.asList("wal_retrieve_retry_interval=500",
                         "yb_subscription_takeover_probe_interval_ms=1000");
  }

  @Override
  protected long toleratedApplyErrors() {
    return killedInCommit.size();
  }

  @Override
  protected String toleratedApplyErrorReason() {
    return "a worker killed during a COMMIT outside a batch counts as an apply error "
           + "(subscriber design doc, limitation 14)";
  }

  @Test
  public void testRandomWorkloadWithApplyRestarts() throws Exception {
    killedInCommit = collectPgLogLines(KILLED_IN_COMMIT);
    long seed = seedFromEnv();
    Random killRnd = new Random(seed ^ 0x5eedL);
    // More rounds than the plain workload: each round kills the worker only a few times.
    runWorkload(seed, intFromEnv("YB_SUB_TXN_SESSIONS", 4), 6,
                intFromEnv("YB_SUB_TXN_PER_ROUND", 200), roundDone -> {
      int kills = 0;
      try {
        // Wait for a worker, let it apply for a moment, kill it.
        while (!roundDone.get()) {
          String pid = scalar(subConn,
              "SELECT pid FROM pg_stat_subscription WHERE subname = '" + SUB_NAME
              + "' AND relid IS NULL AND pid IS NOT NULL");
          if (pid == null) {
            Thread.sleep(100);
            continue;
          }
          Thread.sleep(300 + killRnd.nextInt(1200));
          scalar(subConn, "SELECT pg_terminate_backend(" + pid + ")");
          kills++;
        }
      } catch (Exception e) {
        throw new RuntimeException(e);
      }
      LOG.info("killed the apply worker {} times this round", kills);
      // The loop kills once it sees a worker, even after the round ends, so none means the
      // worker never ran during the round.
      if (kills == 0) {
        throw new IllegalStateException("the apply worker was not killed this round");
      }
    });
  }

  // Covers the flag's default (off).
  @Override
  protected boolean enableReadCommitted() {
    return false;
  }
}
