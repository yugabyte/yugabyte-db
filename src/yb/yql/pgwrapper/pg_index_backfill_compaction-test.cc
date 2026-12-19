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

#include <algorithm>

#include "yb/common/schema.h"

#include "yb/docdb/consensus_frontier.h"

#include "yb/integration-tests/mini_cluster.h"

#include "yb/rocksdb/db.h"

#include "yb/tablet/tablet.h"
#include "yb/tablet/tablet_metadata.h"
#include "yb/tablet/tablet_peer.h"
#include "yb/tablet/transaction_participant.h"

#include "yb/util/backoff_waiter.h"
#include "yb/util/logging_test_util.h"
#include "yb/util/scope_exit.h"
#include "yb/util/test_macros.h"
#include "yb/util/test_thread_holder.h"
#include "yb/util/tsan_util.h"

#include "yb/yql/pgwrapper/pg_mini_test_base.h"

DECLARE_bool(TEST_block_do_backfill);
DECLARE_bool(ysql_disable_index_backfill);
DECLARE_int32(rocksdb_level0_file_num_compaction_trigger);
DECLARE_int32(timestamp_history_retention_interval_sec);

using namespace std::literals;

namespace yb::pgwrapper {

class PgIndexBackfillCompactionTest : public PgMiniTestBase {
 protected:
  // Backfill runs through a Postgres local to each tablet's TServer, and only one TServer has one.
  size_t NumTabletServers() override { return 1; }

  void SetUp() override {
    // Let a compaction drop delete markers right away, and keep background compactions from
    // merging the two files the test sets up.
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_timestamp_history_retention_interval_sec) = 0;
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_rocksdb_level0_file_num_compaction_trigger) = -1;
    PgMiniTestBase::SetUp();
  }

  // PgMiniTestBase turns online index backfill off; production has it on.
  void BeforePgProcessStart() override {
    PgMiniTestBase::BeforePgProcessStart();
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_disable_index_backfill) = false;
  }

  void DoTearDown() override {
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_block_do_backfill) = false;
    PgMiniTestBase::DoTearDown();
  }
};

// Delete markers written during a backfill must survive a compaction that leaves out the file
// holding the backfilled entries they hide.
TEST_F(PgIndexBackfillCompactionTest, DeleteMarkersOutliveBackfilledEntries) {
  auto conn = ASSERT_RESULT(Connect());
  ASSERT_OK(conn.Execute("CREATE TABLE t (k INT PRIMARY KEY, v INT) SPLIT INTO 1 TABLETS"));
  ASSERT_OK(conn.Execute("INSERT INTO t SELECT i, i FROM generate_series(1, 100) AS i"));

  // DoBackfill only runs once the read time is chosen, so the DML below is above it.
  RegexWaiterLogSink backfill_blocked(".*Blocking DoBackfill.*");
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_block_do_backfill) = true;
  Status create_index_status;
  TestThreadHolder thread_holder;
  // Declared after the holder, so it runs before the holder joins the CREATE INDEX thread: an
  // assertion that fires while the backfill is blocked fails the test instead of hanging it.
  auto backfill_unblocker_guard = ScopeExit([] {
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_block_do_backfill) = false;
  });
  thread_holder.AddThreadFunctor([this, &create_index_status] {
    auto index_conn = ASSERT_RESULT(Connect());
    create_index_status = index_conn.Execute("CREATE INDEX idx ON t (v ASC)");
  });
  ASSERT_OK(backfill_blocked.WaitFor(30s * kTimeMultiplier));

  ASSERT_OK(conn.Execute("DELETE FROM t WHERE k <= 50"));
  ASSERT_OK(conn.Execute("UPDATE t SET v = v + 1000 WHERE k > 90"));

  auto peers = ASSERT_RESULT(ListTabletPeersForTableName(
      cluster_.get(), "idx", ListPeersFilter::kLeaders));
  ASSERT_EQ(peers.size(), 1);
  auto tablet = ASSERT_RESULT(peers[0]->shared_tablet());
  auto* db = tablet->regular_db();
  // A transaction counts as running until it is applied, and the flushes below must hold the
  // applied records.
  auto wait_for_applies = [&tablet] {
    return WaitFor([&tablet] {
      return tablet->transaction_participant()->MinRunningHybridTime() == HybridTime::kMax;
    }, 30s * kTimeMultiplier, "No running transactions on the index tablet");
  };
  ASSERT_OK(wait_for_applies());
  const auto after_dml = tablet->clock()->Now();

  // Older file: the delete markers.
  ASSERT_OK(tablet->Flush(tablet::FlushMode::kSync, rocksdb::FlushReason::kTestOnly));
  ASSERT_EQ(db->GetLiveFilesMetaData().size(), 1);

  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_block_do_backfill) = false;
  thread_holder.JoinAll();
  ASSERT_OK(create_index_status);
  ASSERT_OK(WaitFor([&tablet] {
    return !tablet->metadata()->schema()->table_properties().retain_delete_markers();
  }, 30s * kTimeMultiplier, "Backfill done on the index tablet"));

  // Newer file: the backfilled entries, written at the read time.
  ASSERT_OK(tablet->Flush(tablet::FlushMode::kSync, rocksdb::FlushReason::kTestOnly));
  auto files = db->GetLiveFilesMetaData();
  ASSERT_EQ(files.size(), 2);
  std::ranges::sort(files, std::less<>(), &rocksdb::LiveFileMetaData::name_id);
  const auto marker_file_id = files.front().name_id;
  const auto& backfilled_file = files.back();
  ASSERT_LT(
      down_cast<docdb::ConsensusFrontier&>(*backfilled_file.smallest.user_frontier).hybrid_time(),
      after_dml);

  ASSERT_OK(wait_for_applies());

  // Compact the older file alone, as the size-limited post-split compaction does.
  rocksdb::CompactRangeOptions options;
  options.input_size_limit_per_job = 1;
  options.file_number_upper_bound = backfilled_file.name_id;
  ASSERT_OK(db->CompactRange(options, /* begin= */ nullptr, /* end= */ nullptr));
  files = db->GetLiveFilesMetaData();
  ASSERT_EQ(files.size(), 2);
  ASSERT_TRUE(std::ranges::none_of(files, [marker_file_id](const auto& file) {
    return file.name_id == marker_file_id;
  })) << "The compaction did not rewrite the file holding the delete markers";

  const auto query = "/*+ IndexOnlyScan(t idx) */ SELECT count(*) FROM t WHERE v > 0";
  ASSERT_TRUE(ASSERT_RESULT(conn.HasIndexScan(query)));
  ASSERT_EQ(ASSERT_RESULT(conn.FetchRow<int64_t>(query)), 50);
  ASSERT_OK(conn.Fetch("SELECT yb_index_check('idx'::regclass)"));
}

}  // namespace yb::pgwrapper
