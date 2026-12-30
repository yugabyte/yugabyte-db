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

#include <string>

#include "yb/gutil/strings/join.h"

#include "yb/util/format.h"
#include "yb/util/test_util.h"

#include "yb/yql/pggate/pg_session_ops.h"

namespace yb::pggate {

class PgSessionOpsTest : public YBTest {
 protected:
  static tserver::PgReadTimePB ReadTime(tserver::ReadTimeSource source) {
    tserver::PgReadTimePB result;
    result.set_source(source);
    return result;
  }

  void Create(uint64_t number) {
    ops_->CreateReadPoint(
        number, ReadTime(tserver::PICKED_BY_TABLET), /* is_catalog_snapshot= */ false);
  }

  void Switch(uint64_t number, tserver::ReadTimeSource source) {
    ops_->SwitchReadPoint(number, ReadTime(source));
  }

  static std::string ToString(const PgSessionOps::Sent& sent) {
    std::vector<std::string> result;
    for (const auto& op : sent.ops()) {
      const auto& pb = op.pb;
      if (pb.has_begin_transaction()) {
        result.push_back(Format("begin($0)", pb.begin_transaction().number()));
      } else if (pb.has_begin_distributed_transaction()) {
        result.push_back("begin_distributed");
      } else if (pb.has_create_read_point()) {
        result.push_back(Format(
            "create($0, $1)", pb.create_read_point().number(),
            tserver::ReadTimeSource_Name(pb.create_read_point().read_time().source())));
      } else if (pb.has_switch_read_point()) {
        result.push_back(Format(
            "switch($0, $1)", pb.switch_read_point().number(),
            tserver::ReadTimeSource_Name(pb.switch_read_point().read_time().source())));
      } else if (pb.has_close_read_point()) {
        result.push_back(Format("close($0)", pb.close_read_point().number()));
      } else if (pb.has_inherit_read_limits()) {
        result.push_back(Format(
            "inherit($0, $1)", pb.inherit_read_limits().number(), pb.inherit_read_limits().from()));
      }
    }
    return JoinStrings(result, " ");
  }

  std::string Send() {
    return ToString(ops_->Take());
  }

  std::shared_ptr<PgSessionOps> ops_ = std::make_shared<PgSessionOps>();
};

TEST_F(PgSessionOpsTest, SentOnce) {
  ops_->BeginTransaction(5, 3);
  Create(3);
  Switch(3, tserver::PICKED_BY_TABLET);
  ASSERT_EQ(Send(), "begin(5) create(3, PICKED_BY_TABLET)");
  Switch(3, tserver::PICKED_BY_TABLET);
  ASSERT_EQ(Send(), "");
  ops_->BeginDistributedTransaction(IsolationLevel::READ_COMMITTED, 1);
  Switch(3, tserver::PICKED_NOW);
  ASSERT_EQ(Send(), "begin_distributed switch(3, PICKED_NOW)");
  Create(4);
  Switch(4, tserver::PICKED_NOW);
  ops_->CloseReadPoint(3);
  ASSERT_EQ(Send(), "create(4, PICKED_NOW) close(3)");
}

// A function can take many snapshots without sending a request.
TEST_F(PgSessionOpsTest, OpsDoNotPileUp) {
  ops_->BeginTransaction(5, 3);
  Create(3);
  for (uint64_t i = 4; i != 1000; ++i) {
    Create(i);
    ops_->InheritReadLimits(i, 3);
    Switch(3, tserver::PICKED_BY_TABLET);
    Switch(i, tserver::PICKED_BY_TABLET);
    Switch(3, tserver::PICKED_BY_TABLET);
    ops_->CloseReadPoint(i);
  }
  ASSERT_EQ(Send(), "begin(5) create(3, PICKED_BY_TABLET)");
}

TEST_F(PgSessionOpsTest, PutBackKeepsTheOrder) {
  ops_->BeginTransaction(5, 3);
  Create(3);
  auto first = ops_->Take();
  ops_->BeginDistributedTransaction(IsolationLevel::READ_COMMITTED, 1);
  auto second = ops_->Take();
  Create(4);
  second.PutBack();
  first.PutBack();
  ASSERT_EQ(
      Send(), "begin(5) create(3, PICKED_BY_TABLET) begin_distributed create(4, PICKED_BY_TABLET)");
}

// The leader's ops can still be on their way, so a worker says again what it needs.
TEST_F(PgSessionOpsTest, ParallelWorker) {
  ops_->BeginTransaction(1, 1);
  Create(1);
  ops_->JoinTransaction(5, 3);
  Switch(3, tserver::PICKED_NOW);
  ASSERT_EQ(Send(), "begin(5) create(3, PICKED_NOW)");
  Switch(3, tserver::PICKED_NOW);
  ASSERT_EQ(Send(), "");
}

// The read points that are still in use outlive the transaction, for example that of the catalog
// snapshot.
TEST_F(PgSessionOpsTest, PutBackAfterTheTransaction) {
  ops_->BeginTransaction(5, 3);
  Create(3);
  Create(4);
  ops_->BeginDistributedTransaction(IsolationLevel::READ_COMMITTED, 1);
  auto sent = ops_->Take();
  ops_->EndTransaction();
  ops_->BeginTransaction(6, 4);
  Create(7);
  sent.PutBack();
  ASSERT_EQ(Send(), "create(4, PICKED_BY_TABLET) begin(6) create(7, PICKED_BY_TABLET)");
}

}  // namespace yb::pggate
