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
import java.util.List;
import org.junit.Assume;
import org.junit.Test;
import org.junit.runner.RunWith;
import org.junit.runners.Parameterized;
import org.yb.YBParameterizedTestRunner;

/**
 * TestPgSubscriptionConsistencyIndexes with a PostgreSQL publisher.  The vector table is a test
 * of its own here, so that a publisher without pgvector skips it visibly.
 */
@RunWith(value = YBParameterizedTestRunner.class)
public class TestPgSubscriptionConsistencyIndexesPgPublisher
    extends TestPgSubscriptionConsistencyIndexes {

  public TestPgSubscriptionConsistencyIndexesPgPublisher(String replicaIdentity,
                                                        boolean bufferWrites) {
    super(replicaIdentity, bufferWrites);
  }

  @Parameterized.Parameters(name = "{0}_buffer_{1}")
  public static List<Object[]> modes() {
    return postgresModes();
  }

  @Override
  protected boolean postgresPublisher() {
    return true;
  }

  @Test
  @Override
  public void testIndexes() throws Exception {
    runMatrix(Arrays.asList(lsm(false), gin()));
  }

  @Test
  public void testVector() throws Exception {
    Assume.assumeTrue("the PostgreSQL publisher has no pgvector (CREATE EXTENSION vector)",
                      publisherHas("vector"));
    runMatrix(Arrays.asList(vector(false)));
  }
}
