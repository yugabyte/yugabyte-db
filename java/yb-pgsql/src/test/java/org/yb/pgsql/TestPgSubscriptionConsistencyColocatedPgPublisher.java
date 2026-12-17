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

import java.util.List;
import org.junit.runner.RunWith;
import org.junit.runners.Parameterized;
import org.yb.YBParameterizedTestRunner;

/**
 * TestPgSubscriptionConsistencyColocated with a PostgreSQL publisher: only the subscriber's
 * database is colocated.  vec is skipped where the publisher has no pgvector.
 */
@RunWith(value = YBParameterizedTestRunner.class)
public class TestPgSubscriptionConsistencyColocatedPgPublisher
    extends TestPgSubscriptionConsistencyColocated {

  public TestPgSubscriptionConsistencyColocatedPgPublisher(String replicaIdentity,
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
}
