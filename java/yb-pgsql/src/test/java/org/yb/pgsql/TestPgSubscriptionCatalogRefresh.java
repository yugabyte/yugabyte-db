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

import static org.yb.AssertionWrappers.assertEquals;


import org.junit.Test;
import org.junit.runner.RunWith;
import org.yb.YBParameterizedTestRunner;

/**
 * An apply worker must see DDL that another session ran on the subscriber: a
 * replicated change after a local TRUNCATE (which rewrites the table under a
 * new DocDB id) or ALTER TABLE must apply to the table as it is now, not to
 * the relation entry the worker cached before the DDL.
 */
@RunWith(value = YBParameterizedTestRunner.class)
public class TestPgSubscriptionCatalogRefresh extends BasePgSubscriptionApplyTest {
  public TestPgSubscriptionCatalogRefresh(String replicaIdentity) {
    super(replicaIdentity);
  }

  /** A subscriber-local TRUNCATE rewrites the table under a new DocDB id. */
  @Test
  public void testApplyAfterLocalTableRewrite() throws Exception {
    checkApplyAfterLocalDdl("TRUNCATE t");
  }

  /** ADD COLUMN keeps the DocDB table but bumps its schema version. */
  @Test
  public void testApplyAfterLocalAlterTable() throws Exception {
    checkApplyAfterLocalDdl("ALTER TABLE t ADD COLUMN extra int");
  }

  private void checkApplyAfterLocalDdl(String localDdl) throws Exception {
    createReplicatedTable("t", stmt -> {
      stmt.execute("CREATE TABLE t (k int PRIMARY KEY, v text)");
    });

    // Apply one row first, so the worker has the table open and cached.
    insertOnPublisherAndWait(1);
    int pid = applyWorkerPid(subConn, SUB_NAME);
    long errorsBefore = applyErrorCount();

    exec(subConn, localDdl);
    // Let the tserver learn the new catalog version, so the worker's next
    // transaction can see that it moved.
    waitForTServerHeartbeat();

    insertOnPublisherAndWait(2);
    assertEquals("the apply worker must not error on its stale catalog",
                 errorsBefore, applyErrorCount());
    assertEquals("the apply worker must not have restarted",
                 pid, applyWorkerPid(subConn, SUB_NAME));
  }

  private void insertOnPublisherAndWait(int k) throws Exception {
    execOnPublisher("INSERT INTO t (k, v) VALUES (" + k + ", 'v" + k + "')");
    waitForSubscriberValue("SELECT count(*) FROM t WHERE k = " + k, "1");
  }
}
