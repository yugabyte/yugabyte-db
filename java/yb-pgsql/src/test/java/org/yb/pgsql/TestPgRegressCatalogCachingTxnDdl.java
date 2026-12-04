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

import org.junit.Test;
import org.junit.runner.RunWith;
import org.yb.YBTestRunner;

/**
 * Catalog cache tests that need transactional DDL. Debug builds default to legacy DDL, where the
 * master does not raise a table's schema version again when the DDL transaction commits, so these
 * tests pin the mode to check the same thing in every build type.
 */
@RunWith(value=YBTestRunner.class)
public class TestPgRegressCatalogCachingTxnDdl extends BasePgRegressTest {
  @Override
  protected Map<String, String> getTServerFlags() {
    Map<String, String> flagMap = super.getTServerFlags();
    toggleDDLMode(flagMap, /* useLegacy */ false);
    return flagMap;
  }

  @Override
  protected Map<String, String> getMasterFlags() {
    Map<String, String> flagMap = super.getMasterFlags();
    toggleDDLMode(flagMap, /* useLegacy */ false);
    return flagMap;
  }

  @Test
  public void schedule() throws Exception {
    runPgRegressTest("yb_catalog_cache_txn_ddl_schedule");
  }
}
