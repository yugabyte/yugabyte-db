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

#include "yb/common/opid.h"

#include "yb/tserver/cdc_table_poller.h"

#include "yb/util/test_util.h"

namespace yb::tserver {

class SysCatalogRetainedCheckpointTest : public YBTest {};

// A transaction stops being retained once the slot's restart time reaches its commit time, and
// not only once it passes it: a walsender resumes a slot after its restart time.
TEST_F(SysCatalogRetainedCheckpointTest, ReleasedAtRestartTime) {
  SysCatalogRetainedCheckpoint retained;
  retained.Start(OpId(1, 10), /* safe_hybrid_time= */ 100);
  retained.Polled(OpId(1, 20), 200);
  retained.Polled(OpId(1, 30), 300);
  ASSERT_EQ(retained.Retain(199), OpId(1, 10));
  ASSERT_EQ(retained.Retain(200), OpId(1, 20));
  ASSERT_EQ(retained.Retain(299), OpId(1, 20));
  ASSERT_EQ(retained.Retain(300), OpId(1, 30));
  // Never goes back.
  ASSERT_EQ(retained.Retain(0), OpId(1, 30));
}

// What is polled before the safe time that the poller started from is reached counts as committed
// at that safe time, and a poll that brings no newer commit moves the last checkpoint.
TEST_F(SysCatalogRetainedCheckpointTest, PollsWithoutNewerCommits) {
  SysCatalogRetainedCheckpoint retained;
  retained.Start(OpId(1, 10), /* safe_hybrid_time= */ 100);
  retained.Polled(OpId(1, 15), 0);
  ASSERT_EQ(retained.Retain(99), OpId(1, 10));
  ASSERT_EQ(retained.Retain(100), OpId(1, 15));

  retained.Polled(OpId(1, 20), 200);
  retained.Polled(OpId(1, 25), 0);
  retained.Polled(OpId(1, 30), 150);
  ASSERT_EQ(retained.Retain(199), OpId(1, 15));
  ASSERT_EQ(retained.Retain(200), OpId(1, 30));
}

}  // namespace yb::tserver
