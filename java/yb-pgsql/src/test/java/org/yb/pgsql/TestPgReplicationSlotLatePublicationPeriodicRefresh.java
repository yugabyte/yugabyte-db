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

import java.util.Map;
import org.junit.runner.RunWith;
import org.yb.YBTestRunner;

/** Late publications on slots that read the publications at an interval. */
@RunWith(value = YBTestRunner.class)
public class TestPgReplicationSlotLatePublicationPeriodicRefresh
    extends TestPgReplicationSlotLatePublication {
  @Override
  protected boolean usesPeriodicRefresh() {
    return true;
  }

  @Override
  protected boolean usesTransactionalDdl() {
    return false;
  }

  @Override
  protected void addModeFlags(Map<String, String> flagMap) {
    flagMap.put("ysql_yb_enable_implicit_dynamic_tables_logical_replication", "false");
    flagMap.put("ysql_yb_enable_replication_slot_transactional_ddl", "false");
  }
}
