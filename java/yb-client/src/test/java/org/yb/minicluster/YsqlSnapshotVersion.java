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

package org.yb.minicluster;

public enum YsqlSnapshotVersion {
  /**
   * Catalog of the first build on the current PostgreSQL major version: master build
   * 2.33.0.0-b129, the first build on PG19.
   */
  EARLIEST,

  /** Latest (current) snapshot. */
  LATEST
}
