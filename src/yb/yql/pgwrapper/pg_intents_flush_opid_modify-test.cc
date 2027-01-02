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

#include "yb/yql/pgwrapper/pg_mini_test_base.h"

#include "yb/integration-tests/mini_cluster.h"
#include "yb/tablet/tablet.h"
#include "yb/tablet/tablet_bootstrap_if.h"
#include "yb/tablet/tablet_peer.h"
#include "yb/rocksdb/db.h"

#include "yb/util/backoff_waiter.h"
#include "yb/util/size_literals.h"
#include "yb/util/test_macros.h"

DECLARE_bool(advance_intents_flushed_op_id_to_match_regular);
DECLARE_int32(force_idle_intents_db_flush_sec);
DECLARE_int32(intents_flush_max_delay_ms);
DECLARE_int32(num_raft_ops_to_force_idle_intents_db_to_flush);
DECLARE_uint64(initial_log_segment_size_bytes);
DECLARE_uint64(intents_db_wal_size_mb_to_force_flush);
DECLARE_uint64(log_segment_size_bytes);

namespace yb::pgwrapper {

class PgMiniTestIntentsFlushOpId : public PgMiniTestBase {
 protected:
  void SetUp() override {
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_advance_intents_flushed_op_id_to_match_regular) = true;
    PgMiniTestBase::SetUp();
  }

  Result<tablet::TabletPtr> CreateTableAndGetTablet(PGConn& conn) {
    RETURN_NOT_OK(conn.Execute(
        "CREATE TABLE test_table (id INT PRIMARY KEY, value TEXT) SPLIT INTO 1 TABLETS"));
    auto table_id = VERIFY_RESULT(GetTableIDFromTableName("test_table"));
    auto peers = ListTableActiveTabletLeadersPeers(cluster_.get(), table_id);
    SCHECK_EQ(peers.size(), 1U, IllegalState, "Wrong number of tablet leaders");
    return peers[0]->shared_tablet();
  }
};

TEST_F(PgMiniTestIntentsFlushOpId, TestIntentsFlushOpIdAfterIndexCreation) {
  auto conn = ASSERT_RESULT(Connect());
  ASSERT_OK(conn.Execute(
    "CREATE TABLE test_table (id INT PRIMARY KEY, value TEXT) SPLIT INTO 1 TABLETS"));

  // Populate some rows without using txn (fast-path), so it will skip intents db.
  constexpr int kNumRows = 1000;
  for (int i = 0; i < kNumRows; ++i) {
    ASSERT_OK(conn.ExecuteFormat("INSERT INTO test_table VALUES ($0, 'value_$0')", i));
    if (i % 10 == 9) {
      ASSERT_OK(cluster_->FlushTablets(tablet::FlushMode::kSync));
    }
  }

  // Find all tablet peers for this table
  auto table_id = ASSERT_RESULT(GetTableIDFromTableName("test_table"));
  auto tablet_peers = ListTableActiveTabletLeadersPeers(cluster_.get(), table_id);
  ASSERT_GT(tablet_peers.size(), 0) << "No tablet peers found for table";

  // Verify the difference of flushed OpId between intents DB and regular DB is less than 100
  for (const auto& peer : tablet_peers) {
    auto tablet = ASSERT_RESULT(peer->shared_tablet());

    // Get flushed OpIds for both regular and intents DB
    auto persistent_state = ASSERT_RESULT(tablet->GetPersistentState(false));

    ASSERT_TRUE(persistent_state.regular.valid() && persistent_state.intents.valid())
        << "Regular and intents flushed OpId should be valid for tablet " << peer->tablet_id();
    auto op_id_diff = persistent_state.regular.index - persistent_state.intents.index;
    LOG(INFO) << "Tablet " << peer->tablet_id()
              << ": Regular DB flushed OpId: " << persistent_state.regular
              << ", Intents DB flushed OpId: " << persistent_state.intents
              << ", Difference: " << op_id_diff;
    ASSERT_LE(persistent_state.intents.index, persistent_state.regular.index);

    ASSERT_EQ(op_id_diff, 0)
        << "Difference between intents DB and regular DB flushed OpId ("
        << op_id_diff << ") should be 0 for tablet " << peer->tablet_id()
        << ". Regular OpId: " << persistent_state.regular
        << ", Intents OpId: " << persistent_state.intents;
  }
}

// Applies that only took row locks leave the regular DB memtable with frontiers only.
// They must neither hold the intents flush nor WAL GC.
TEST_F(PgMiniTestIntentsFlushOpId, LockOnlyApplyDoesNotHoldIntentsFlush) {
  constexpr auto kMaxDelay = 30s;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_intents_flush_max_delay_ms) =
      static_cast<int32_t>(ToMilliseconds(kMaxDelay));

  auto conn = ASSERT_RESULT(Connect());
  auto tablet = ASSERT_RESULT(CreateTableAndGetTablet(conn));
  ASSERT_OK(conn.Execute("INSERT INTO test_table VALUES (1, 'a')"));
  ASSERT_OK(cluster_->FlushTablets(tablet::FlushMode::kSync));

  ASSERT_OK(conn.StartTransaction(IsolationLevel::SNAPSHOT_ISOLATION));
  ASSERT_OK(conn.Fetch("SELECT * FROM test_table WHERE id = 1 FOR KEY SHARE"));
  ASSERT_OK(conn.CommitTransaction());

  auto* regular_db = tablet->regular_db();
  ASSERT_OK(WaitFor([regular_db] {
    return regular_db->GetFlushAbility(rocksdb::IncludeMemTableWithoutEntries::kTrue) ==
           rocksdb::FlushAbility::kHasNewData;
  }, 10s, "Apply frontiers in regular DB"));
  ASSERT_EQ(regular_db->GetFlushAbility(rocksdb::IncludeMemTableWithoutEntries::kFalse),
            rocksdb::FlushAbility::kNoNewData);
  ASSERT_EQ(
      tablet->intents_db()->GetFlushAbility(rocksdb::IncludeMemTableWithoutEntries::kTrue),
      rocksdb::FlushAbility::kHasNewData);

  auto start = CoarseMonoClock::Now();
  ASSERT_OK(tablet->Flush(
      tablet::FlushMode::kSync, tablet::FlushFlags::kIntents, rocksdb::FlushReason::kAdminFlush));
  auto passed = CoarseMonoClock::Now() - start;
  LOG(INFO) << "Intents flush took " << MonoDelta(passed);
  ASSERT_LT(passed, kMaxDelay / 2);

  auto persistent_state = ASSERT_RESULT(tablet->GetPersistentState(true));
  ASSERT_FALSE(persistent_state.regular.valid()) << persistent_state.regular;
}

// An intents DB that gets no more writes is flushed after force_idle_intents_db_flush_sec, even
// with fewer than num_raft_ops_to_force_idle_intents_db_to_flush operations after its last write.
TEST_F(PgMiniTestIntentsFlushOpId, ForceIdleIntentsFlushByTime) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_num_raft_ops_to_force_idle_intents_db_to_flush) = 1000000;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_force_idle_intents_db_flush_sec) = 1;

  auto conn = ASSERT_RESULT(Connect());
  auto tablet = ASSERT_RESULT(CreateTableAndGetTablet(conn));
  ASSERT_OK(conn.StartTransaction(IsolationLevel::SNAPSHOT_ISOLATION));
  ASSERT_OK(conn.Execute("INSERT INTO test_table VALUES (1, 'a'), (2, 'b')"));
  ASSERT_OK(conn.CommitTransaction());

  auto* intents_db = tablet->intents_db();
  ASSERT_OK(WaitFor([intents_db] {
    return intents_db->GetFlushAbility(rocksdb::IncludeMemTableWithoutEntries::kTrue) ==
           rocksdb::FlushAbility::kNoNewData;
  }, 30s, "Idle intents DB flush"));
}

// Steady non-transactional writes with a transaction every 100 operations keep the newest intents
// op recent, so the idle intents flush never runs and the intents DB holds the WAL.
TEST_F(PgMiniTestIntentsFlushOpId, IntentsFlushByWalSize) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_initial_log_segment_size_bytes) = 256_KB;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_log_segment_size_bytes) = 256_KB;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_intents_db_wal_size_mb_to_force_flush) = 1;
  constexpr int kNumWrites = 1000;
  constexpr int kWritesPerTransaction = 100;
  ASSERT_LT(kWritesPerTransaction, FLAGS_num_raft_ops_to_force_idle_intents_db_to_flush);

  auto conn = ASSERT_RESULT(Connect());
  auto tablet = ASSERT_RESULT(CreateTableAndGetTablet(conn));
  auto initial_intents_op_id = ASSERT_RESULT(tablet->GetPersistentState(false)).intents;
  for (int i = 0; i != kNumWrites; ++i) {
    if (i % kWritesPerTransaction == 0) {
      ASSERT_OK(conn.StartTransaction(IsolationLevel::SNAPSHOT_ISOLATION));
      ASSERT_OK(conn.ExecuteFormat("INSERT INTO test_table VALUES ($0, 'a')", -1 - i));
      ASSERT_OK(conn.CommitTransaction());
    }
    ASSERT_OK(conn.ExecuteFormat("INSERT INTO test_table VALUES ($0, repeat('x', 10000))", i));
  }

  ASSERT_OK(WaitFor([&tablet, &initial_intents_op_id]() -> Result<bool> {
    auto intents_op_id = VERIFY_RESULT(tablet->GetPersistentState(false)).intents;
    LOG(INFO) << "Intents flushed op id: " << intents_op_id;
    return intents_op_id.index > initial_intents_op_id.index;
  }, 30s, "Intents flush"));
}

} // namespace yb::pgwrapper
