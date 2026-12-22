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

#include "yb/client/error.h"
#include "yb/client/session.h"
#include "yb/client/snapshot_test_util.h"
#include "yb/client/table.h"
#include "yb/client/transaction.h"
#include "yb/client/yb_table_name.h"

#include "yb/common/transaction_error.h"

#include "yb/consensus/raft_consensus.h"

#include "yb/master/master_backup.proxy.h"

#include "yb/rocksdb/db.h"

#include "yb/tablet/tablet.h"
#include "yb/tablet/tablet_peer.h"
#include "yb/tablet/tablet_retention_policy.h"
#include "yb/tablet/tablet_snapshots.h"
#include "yb/tablet/transaction_participant.h"

#include "yb/tserver/mini_tablet_server.h"
#include "yb/tserver/tablet_server.h"

#include "yb/util/backoff_waiter.h"
#include "yb/util/debug.h"
#include "yb/util/logging_test_util.h"
#include "yb/util/sync_point.h"
#include "yb/util/test_thread_holder.h"

using namespace std::literals;
using yb::master::SysSnapshotEntryPB;

DECLARE_bool(TEST_disable_apply_committed_transactions);
DECLARE_bool(enable_history_cutoff_propagation);
DECLARE_bool(enable_load_balancing);
DECLARE_bool(flush_rocksdb_on_shutdown);
DECLARE_int32(TEST_inject_load_transaction_delay_ms);
DECLARE_int32(TEST_inject_status_resolver_complete_delay_ms);
DECLARE_int32(history_cutoff_propagation_interval_ms);
DECLARE_int32(master_ts_rpc_timeout_ms);
DECLARE_int32(raft_heartbeat_interval_ms);
DECLARE_int32(timestamp_history_retention_interval_sec);
DECLARE_int32(timestamp_syscatalog_history_retention_interval_sec);
DECLARE_int32(txn_max_apply_batch_records);
DECLARE_int32(unresponsive_ts_rpc_timeout_ms);
DECLARE_int64(max_concurrent_snapshot_rpcs);
DECLARE_uint64(max_clock_skew_usec);
DECLARE_uint64(snapshot_coordinator_cleanup_delay_ms);
DECLARE_uint64(snapshot_coordinator_poll_interval_ms);
DECLARE_uint64(transaction_resend_applying_interval_usec);
DECLARE_bool(allow_encryption_at_rest);

namespace yb {
namespace client {

using ImportedSnapshotData = google::protobuf::RepeatedPtrField<
    master::ImportSnapshotMetaResponsePB::TableMetaPB>;

YB_STRONGLY_TYPED_BOOL(ShutdownFollower);
YB_STRONGLY_TYPED_BOOL(UsePitr);

class BackupTxnTest : public TransactionTestBase<MiniCluster> {
 protected:
  void SetUp() override {
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_enable_history_cutoff_propagation) = true;
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_allow_encryption_at_rest) = false;
    SetIsolationLevel(IsolationLevel::SNAPSHOT_ISOLATION);
    mini_cluster_opt_.num_masters = 3;
    TransactionTestBase::SetUp();
    snapshot_util_ = std::make_unique<SnapshotTestUtil>();
    snapshot_util_->SetProxy(&client_->proxy_cache());
    snapshot_util_->SetCluster(cluster_.get());
  }

  void DoBeforeTearDown() override {
    if (!testing::Test::HasFailure()) {
      ANNOTATE_UNPROTECTED_WRITE(FLAGS_flush_rocksdb_on_shutdown) = false;
      ASSERT_OK(cluster_->RestartSync());
    }

    TransactionTestBase::DoBeforeTearDown();
  }

  Status WaitAllSnapshotsDeleted() {
    RETURN_NOT_OK(snapshot_util_->WaitAllSnapshotsDeleted());
    // Check if deleted in DocDB.
    return WaitFor([this]() -> Result<bool> {
      auto peers = ListTabletPeers(cluster_.get(), ListPeersFilter::kAll);
      for (const auto& peer : peers) {
        auto db = VERIFY_RESULT(peer->shared_tablet())->regular_db();
        if (!db) {
          continue;
        }
        auto dir = tablet::TabletSnapshots::SnapshotsDirName(db->GetName());
        auto children = VERIFY_RESULT(Env::Default()->GetChildren(dir, ExcludeDots::kTrue));
        if (!children.empty()) {
          LOG(INFO) << peer->LogPrefix() << "Children: " << AsString(children);
          return false;
        }
      }
      return true;
    }, kWaitTimeout * kTimeMultiplier, "Delete on tablets");
  }

  Result<bool> IsSnapshotImportDone(const ImportedSnapshotData& data) {
    for (const auto& table : data) {
      RETURN_NOT_OK(client_->OpenTable(table.table_ids().new_id()));
    }

    return true;
  }

  // Checks that all replicas of each tablet have the same regular DB records.
  void CheckReplicasMatch() {
    ASSERT_OK(WaitAllReplicasSynchronizedWithLeader(
        cluster_.get(), kWaitTimeout * kTimeMultiplier, RequireLeaderIsReady::kFalse,
        WaitForApplied::kTrue));
    std::map<TabletId, std::vector<std::pair<std::string, std::vector<std::string>>>> dumps;
    for (const auto& peer : ListTableTabletPeers(cluster_.get(), table_->id())) {
      std::vector<std::string> dump;
      ASSERT_RESULT(peer->shared_tablet())->TEST_DocDBDumpToContainer(
          dump, docdb::IncludeIntents::kFalse);
      dumps[peer->tablet_id()].emplace_back(peer->permanent_uuid(), std::move(dump));
    }
    for (const auto& [tablet_id, replicas] : dumps) {
      const auto& [first_uuid, first_dump] = replicas.front();
      for (const auto& [uuid, dump] : replicas) {
        ASSERT_TRUE(dump == first_dump)
            << "T " << tablet_id << ": " << dump.size() << " records on " << uuid << " vs "
            << first_dump.size() << " on " << first_uuid;
      }
    }
  }

  Result<tablet::TabletPeerPtr> TabletLeader() {
    RETURN_NOT_OK(WaitForTableLeaders(
        cluster_.get(), table_->id(), kWaitTimeout * kTimeMultiplier));
    auto leaders = ListTableTabletPeers(cluster_.get(), table_->id(), ListPeersFilter::kLeaders);
    SCHECK(!leaders.empty(), IllegalState, "No leaders");
    return leaders.front();
  }

  void TestDeleteTable(bool restart_masters);
  void TestDeleteSnapshot(bool compact_and_restart);
  void TestLargeTransactionApplyingOnFollower(ShutdownFollower shutdown_follower);
  void TestCommittedTransactionNotLoadedAfterRestart(UsePitr use_pitr);

  std::unique_ptr<SnapshotTestUtil> snapshot_util_;
};

TEST_F(BackupTxnTest, Simple) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_max_clock_skew_usec) =
      std::chrono::duration_cast<std::chrono::microseconds>(1s).count() * kTimeMultiplier;
  ASSERT_NO_FATALS(WriteData());

  TxnSnapshotId snapshot_id = ASSERT_RESULT(snapshot_util_->StartSnapshot(table_));

  bool has_pending = false;
  ASSERT_OK(WaitFor([this, &snapshot_id, &has_pending]() -> Result<bool> {
    if (!VERIFY_RESULT(snapshot_util_->IsSnapshotDone(snapshot_id))) {
      has_pending = true;
      return false;
    }
    return true;
  }, 10s, "Snapshot done"));

  ASSERT_TRUE(has_pending);

  ASSERT_OK(snapshot_util_->VerifySnapshot(snapshot_id, SysSnapshotEntryPB::COMPLETE,
                                           table_.table()->GetPartitionCount()));

  ASSERT_NO_FATALS(WriteData(WriteOpType::UPDATE));
  ASSERT_NO_FATALS(VerifyData(1, WriteOpType::UPDATE));

  ASSERT_OK(snapshot_util_->RestoreSnapshot(snapshot_id));

  ASSERT_NO_FATALS(VerifyData(/* num_transactions=*/ 1, WriteOpType::INSERT));
}

TEST_F(BackupTxnTest, PointInTimeRestore) {
  ASSERT_NO_FATALS(WriteData());
  auto hybrid_time = cluster_->mini_tablet_server(0)->server()->Clock()->Now();
  ASSERT_NO_FATALS(WriteData(WriteOpType::UPDATE));

  auto snapshot_id = ASSERT_RESULT(snapshot_util_->CreateSnapshot(table_));
  ASSERT_OK(snapshot_util_->VerifySnapshot(snapshot_id, SysSnapshotEntryPB::COMPLETE,
                                           table_.table()->GetPartitionCount()));

  ASSERT_OK(snapshot_util_->RestoreSnapshot(snapshot_id, hybrid_time));

  ASSERT_NO_FATALS(VerifyData(/* num_transactions=*/ 1, WriteOpType::INSERT));
}

// This test writes a lot of update to the same key.
// Then takes snapshot and restores it to time before the write.
// So we test how filtering iterator works in case where a lot of record should be skipped.
TEST_F(BackupTxnTest, PointInTimeBigSkipRestore) {
  // Slower builds and mac CI hosts cannot drain the write backlog before the snapshot wait ends.
  constexpr int kNumWrites = RegularBuildVsDebugVsSanitizers(kIsMac ? 20000 : 100000, 20000, 100);
  constexpr int kKey = 123;

  std::vector<std::future<FlushStatus>> futures;
  auto session = CreateSession();
  ASSERT_OK(WriteRow(session, kKey, 0));
  auto hybrid_time = cluster_->mini_tablet_server(0)->server()->Clock()->Now();
  for (int r = 1; r <= kNumWrites; ++r) {
    ASSERT_OK(WriteRow(session, kKey, r, WriteOpType::INSERT, client::Flush::kFalse));
    futures.push_back(session->FlushFuture());
  }

  int good = 0;
  for (auto& future : futures) {
    if (future.get().status.ok()) {
      ++good;
    }
  }

  LOG(INFO) << "Total good: " << good;

  auto snapshot_id = ASSERT_RESULT(snapshot_util_->CreateSnapshot(table_));
  ASSERT_OK(snapshot_util_->VerifySnapshot(snapshot_id, SysSnapshotEntryPB::COMPLETE,
                                           table_.table()->GetPartitionCount()));

  ASSERT_OK(snapshot_util_->RestoreSnapshot(snapshot_id, hybrid_time));

  auto value = ASSERT_RESULT(SelectRow(session, kKey));
  ASSERT_EQ(value, 0);
}

// Restore to the time before current history cutoff.
TEST_F(BackupTxnTest, PointInTimeRestoreBeforeHistoryCutoff) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_history_cutoff_propagation_interval_ms) = 1;

  ASSERT_NO_FATALS(WriteData());
  auto hybrid_time = cluster_->mini_tablet_server(0)->server()->Clock()->Now();
  ASSERT_NO_FATALS(WriteData(WriteOpType::UPDATE));

  auto snapshot_id = ASSERT_RESULT(snapshot_util_->CreateSnapshot(table_));
  ASSERT_OK(snapshot_util_->VerifySnapshot(snapshot_id, SysSnapshotEntryPB::COMPLETE,
                                           table_.table()->GetPartitionCount()));

  ANNOTATE_UNPROTECTED_WRITE(FLAGS_timestamp_history_retention_interval_sec) = 0;

  ASSERT_OK(WaitFor([this, hybrid_time]() -> Result<bool> {
    auto peers = ListTabletPeers(cluster_.get(), ListPeersFilter::kLeaders);
    for (const auto& peer : peers) {
      // History cutoff is not moved for tablets w/o writes after current history cutoff.
      // So just ignore such tablets.
      auto tablet = peer->shared_tablet_maybe_null();
      if (!tablet) {
        continue;
      }
      if (tablet->mvcc_manager()->LastReplicatedHybridTime() < hybrid_time) {
        continue;
      }
      // Check that history cutoff is after hybrid_time.
      auto read_operation = tablet::ScopedReadOperation::Create(
          tablet.get(), tablet::RequireLease::kTrue, ReadHybridTime::SingleTime(hybrid_time));
      if (read_operation.ok()) {
        auto policy = tablet->RetentionPolicy();
        LOG(INFO) << "Pending history cutoff, tablet: " << peer->tablet_id()
                  << ", current: "
                  << policy->GetRetentionDirective().history_cutoff
                                                    .primary_cutoff_ht
                  << ", desired: " << hybrid_time;
        return false;
      }
      if (!read_operation.status().IsSnapshotTooOld()) {
        return read_operation.status();
      }
    }
    return true;
  }, kWaitTimeout, "History retention move past hybrid time"));

  ASSERT_OK(snapshot_util_->RestoreSnapshot(snapshot_id, hybrid_time));

  ASSERT_NO_FATALS(VerifyData(/* num_transactions=*/ 1, WriteOpType::INSERT));
}

TEST_F(BackupTxnTest, Persistence) {
  LOG(INFO) << "Write data";

  ASSERT_NO_FATALS(WriteData());

  LOG(INFO) << "Create snapshot";

  auto snapshot_id = ASSERT_RESULT(snapshot_util_->CreateSnapshot(table_));

  LOG(INFO) << "First restart";

  ASSERT_OK(ASSERT_RESULT(cluster_->GetLeaderMiniMaster())->Restart());
  ASSERT_OK(snapshot_util_->VerifySnapshot(snapshot_id, SysSnapshotEntryPB::COMPLETE,
                                           table_.table()->GetPartitionCount()));

  LOG(INFO) << "Create namespace";

  // Create namespace and flush, to avoid replaying logs in the master tablet containing the
  // CREATE_ON_MASTER operation for the snapshot.
  ASSERT_OK(client_->CreateNamespaceIfNotExists(kTableName.namespace_name() + "_Test",
                                                kTableName.namespace_type()));

  LOG(INFO) << "Flush";

  auto tablet_peer = ASSERT_RESULT(cluster_->GetLeaderMiniMaster())->tablet_peer();
  auto tablet = ASSERT_RESULT(tablet_peer->shared_tablet());
  ASSERT_OK(tablet->Flush(tablet::FlushMode::kSync, rocksdb::FlushReason::kTestOnly));

  LOG(INFO) << "Second restart";

  ASSERT_OK(ASSERT_RESULT(cluster_->GetLeaderMiniMaster())->Restart());

  LOG(INFO) << "Verify";

  ASSERT_OK(snapshot_util_->VerifySnapshot(snapshot_id, SysSnapshotEntryPB::COMPLETE,
                                           table_.table()->GetPartitionCount()));
}

void BackupTxnTest::TestDeleteSnapshot(bool compact_and_restart) {
  ASSERT_NO_FATALS(WriteData());
  auto snapshot_id = ASSERT_RESULT(snapshot_util_->CreateSnapshot(table_));
  ASSERT_OK(snapshot_util_->VerifySnapshot(snapshot_id, SysSnapshotEntryPB::COMPLETE,
                                           table_.table()->GetPartitionCount()));
  ASSERT_OK(snapshot_util_->DeleteSnapshot(snapshot_id));
  if (compact_and_restart) {
    for (size_t i = 0; i != cluster_->num_masters(); ++i) {
      ASSERT_OK(ASSERT_RESULT(cluster_->mini_master(i)->tablet_peer()->shared_tablet())
                    ->ForceManualRocksDBCompact());
    }
    ASSERT_OK(cluster_->RestartSync());
  }
  ASSERT_OK(snapshot_util_->WaitAllSnapshotsDeleted());

  ANNOTATE_UNPROTECTED_WRITE(FLAGS_snapshot_coordinator_cleanup_delay_ms) = 1000;

  ASSERT_OK(snapshot_util_->WaitAllSnapshotsCleaned());
}

TEST_F(BackupTxnTest, Delete) {
  TestDeleteSnapshot(/* compact_and_restart= */ false);
}

TEST_F(BackupTxnTest, DeleteWithCompaction) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_enable_history_cutoff_propagation) = false;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_timestamp_history_retention_interval_sec) = 0;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_timestamp_syscatalog_history_retention_interval_sec) = 0;

  TestDeleteSnapshot(/* compact_and_restart= */ true);
}

TEST_F(BackupTxnTest, CleanupAfterRestart) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_snapshot_coordinator_cleanup_delay_ms) = 300000;

  ASSERT_NO_FATALS(WriteData());
  auto snapshot_id = ASSERT_RESULT(snapshot_util_->CreateSnapshot(table_));
  ASSERT_OK(snapshot_util_->VerifySnapshot(snapshot_id, SysSnapshotEntryPB::COMPLETE,
                                           table_.table()->GetPartitionCount()));
  ASSERT_OK(snapshot_util_->DeleteSnapshot(snapshot_id));
  ASSERT_OK(snapshot_util_->WaitAllSnapshotsDeleted());

  ASSERT_FALSE(ASSERT_RESULT(snapshot_util_->ListSnapshots()).empty());

  ANNOTATE_UNPROTECTED_WRITE(FLAGS_snapshot_coordinator_cleanup_delay_ms) = 1000;
  ASSERT_OK(ASSERT_RESULT(cluster_->GetLeaderMiniMaster())->Restart());

  ASSERT_OK(snapshot_util_->WaitAllSnapshotsCleaned());
}

TEST_F(BackupTxnTest, ImportMeta) {
  ASSERT_NO_FATALS(WriteData());
  auto snapshot_id = ASSERT_RESULT(snapshot_util_->CreateSnapshot(table_));
  ASSERT_OK(snapshot_util_->VerifySnapshot(snapshot_id, SysSnapshotEntryPB::COMPLETE,
                                           table_.table()->GetPartitionCount()));

  auto snapshots = ASSERT_RESULT(snapshot_util_->ListSnapshots(
      snapshot_id, ListDeleted::kFalse, PrepareForBackup::kTrue));
  ASSERT_EQ(snapshots.size(), 1);

  ASSERT_OK(snapshot_util_->DeleteSnapshot(snapshot_id));
  ASSERT_OK(snapshot_util_->WaitAllSnapshotsDeleted());
  ASSERT_OK(client_->DeleteTable(kTableName));
  ASSERT_OK(client_->DeleteNamespace(kTableName.namespace_name()));

  auto import_data = ASSERT_RESULT(snapshot_util_->StartImportSnapshot(snapshots[0]));

  ASSERT_OK(WaitFor([this, import_data] {
    return IsSnapshotImportDone(import_data);
  }, kWaitTimeout * kTimeMultiplier, "Complete import snapshot"));

  ASSERT_OK(table_.Open(kTableName, client_.get()));

  ASSERT_NO_FATALS(WriteData());
}

TEST_F(BackupTxnTest, Retry) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_unresponsive_ts_rpc_timeout_ms) = 1000;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_snapshot_coordinator_poll_interval_ms) = 1000;

  ASSERT_NO_FATALS(WriteData());

  ShutdownAllTServers(cluster_.get());

  TxnSnapshotId snapshot_id = ASSERT_RESULT(snapshot_util_->StartSnapshot(table_));

  std::this_thread::sleep_for(FLAGS_unresponsive_ts_rpc_timeout_ms * 1ms + 1s);

  ASSERT_OK(snapshot_util_->VerifySnapshot(snapshot_id, SysSnapshotEntryPB::CREATING,
                                           table_.table()->GetPartitionCount()));

  ASSERT_OK(StartAllTServers(cluster_.get()));

  ASSERT_OK(snapshot_util_->WaitSnapshotDone(snapshot_id, 15s));

  ASSERT_NO_FATALS(VerifyData());

  ASSERT_NO_FATALS(WriteData(WriteOpType::UPDATE));
  ASSERT_NO_FATALS(VerifyData(WriteOpType::UPDATE));

  ASSERT_OK(snapshot_util_->RestoreSnapshot(snapshot_id));

  ASSERT_NO_FATALS(VerifyData());
}

TEST_F(BackupTxnTest, Failure) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_timestamp_history_retention_interval_sec) = 0;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_history_cutoff_propagation_interval_ms) = 1;

  ASSERT_NO_FATALS(WriteData());

  ShutdownAllTServers(cluster_.get());

  TxnSnapshotId snapshot_id = ASSERT_RESULT(snapshot_util_->StartSnapshot(table_));

  ASSERT_OK(snapshot_util_->VerifySnapshot(snapshot_id, SysSnapshotEntryPB::CREATING,
                                           table_.table()->GetPartitionCount()));

  ShutdownAllMasters(cluster_.get());

  ASSERT_OK(StartAllTServers(cluster_.get()));

  // Wait 2 rounds to be sure that very recent history cutoff committed.
  std::this_thread::sleep_for(FLAGS_raft_heartbeat_interval_ms * 2ms * kTimeMultiplier);

  ASSERT_OK(StartAllMasters(cluster_.get()));

  ASSERT_OK(snapshot_util_->WaitSnapshotInState(snapshot_id, SysSnapshotEntryPB::FAILED, 30s));
}

TEST_F(BackupTxnTest, Restart) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_timestamp_history_retention_interval_sec) =
      std::chrono::duration_cast<std::chrono::seconds>(kWaitTimeout).count() *
      kTimeMultiplier;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_history_cutoff_propagation_interval_ms) = 1;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_flush_rocksdb_on_shutdown) = false;

  ASSERT_NO_FATALS(WriteData());
  auto snapshot_id = ASSERT_RESULT(snapshot_util_->CreateSnapshot(table_));

  ShutdownAllMasters(cluster_.get());

  // Wait 2 rounds to be sure that very recent history cutoff committed.
  std::this_thread::sleep_for((FLAGS_timestamp_history_retention_interval_sec + 1) * 1s);

  ASSERT_OK(StartAllMasters(cluster_.get()));

  ASSERT_OK(snapshot_util_->WaitSnapshotInState(snapshot_id, SysSnapshotEntryPB::COMPLETE, 1s));
}

TEST_F(BackupTxnTest, CompleteAndBounceMaster) {
  ASSERT_NO_FATALS(WriteData());
  auto snapshot_id = ASSERT_RESULT(snapshot_util_->CreateSnapshot(table_));

  std::this_thread::sleep_for(1s);

  ASSERT_OK(client_->DeleteTable(kTableName));

  auto leader = ASSERT_RESULT(cluster_->GetLeaderMiniMaster());
  leader->Shutdown();

  ASSERT_OK(snapshot_util_->WaitSnapshotInState(snapshot_id, SysSnapshotEntryPB::COMPLETE, 1s));

  ASSERT_OK(leader->Start());
}

TEST_F(BackupTxnTest, FlushSysCatalogAndDelete) {
  ASSERT_NO_FATALS(WriteData());
  auto snapshot_id = ASSERT_RESULT(snapshot_util_->CreateSnapshot(table_));

  for (size_t i = 0; i != cluster_->num_masters(); ++i) {
    auto tablet_peer = cluster_->mini_master(i)->tablet_peer();
    auto tablet = ASSERT_RESULT(tablet_peer->shared_tablet());
    ASSERT_OK(tablet->Flush(tablet::FlushMode::kSync, rocksdb::FlushReason::kTestOnly));
  }

  ShutdownAllTServers(cluster_.get());
  ASSERT_OK(snapshot_util_->DeleteSnapshot(snapshot_id));

  ANNOTATE_UNPROTECTED_WRITE(FLAGS_flush_rocksdb_on_shutdown) = false;
  ShutdownAllMasters(cluster_.get());

  LOG(INFO) << "Start masters";

  ASSERT_OK(StartAllMasters(cluster_.get()));
  ASSERT_OK(StartAllTServers(cluster_.get()));

  ASSERT_OK(snapshot_util_->WaitSnapshotInState(snapshot_id, SysSnapshotEntryPB::DELETED, 30s));
}

// Workload writes same value across all keys in a txn, using sevaral txns in concurrently.
// Checks that after restore all keys/tablets report same value.
TEST_F(BackupTxnTest, Consistency) {
  constexpr int kThreads = 5;
  constexpr int kKeys = 10;

  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_inject_status_resolver_complete_delay_ms) = 100;

  TestThreadHolder thread_holder;
  std::atomic<int> value(0);

  for (int i = 0; i != kThreads; ++i) {
    thread_holder.AddThreadFunctor([this, &stop = thread_holder.stop_flag(), &value] {
      auto session = CreateSession();
      while (!stop.load(std::memory_order_acquire)) {
        auto txn = CreateTransaction();
        session->SetTransaction(txn);
        auto v = value.fetch_add(1, std::memory_order_acq_rel);
        for (int j = 0; j != kKeys; ++j) {
          ASSERT_OK(WriteRow(session, j, v, WriteOpType::INSERT, Flush::kFalse));
        }
        auto status = session->TEST_Flush();
        if (status.ok()) {
          status = txn->CommitFuture().get();
        }
        if (!status.ok()) {
          TransactionError txn_error(status);
          ASSERT_TRUE(txn_error == TransactionErrorCode::kConflict ||
                      txn_error == TransactionErrorCode::kAborted ||
                      status.IsCombined()) << status;
        } else {
          LOG(INFO) << "Committed: " << txn->id() << ", written: " << v;
        }
      }
    });
  }

  while (value.load(std::memory_order_acquire) < 100) {
    std::this_thread::sleep_for(5ms);
  }

  auto snapshot_id = ASSERT_RESULT(snapshot_util_->CreateSnapshot(table_));

  thread_holder.Stop();

  ASSERT_OK(snapshot_util_->RestoreSnapshot(snapshot_id));

  auto session = CreateSession();
  int restored_value = -1;
  for (int j = 0; j != kKeys; ++j) {
    auto current_value = ASSERT_RESULT(SelectRow(session, j));
    LOG(INFO) << "Key: " << j << ", value: " << current_value;
    if (restored_value == -1) {
      restored_value = current_value;
    } else {
      ASSERT_EQ(restored_value, current_value);
    }
  }

  LOG(INFO) << "Value: " << restored_value;
}

// A follower creates its snapshot checkpoint when it applies the snapshot operation. Intents of a
// large transaction committed before the snapshot hybrid time could still be written to its
// regular DB by ApplyIntentsTask at that point, and restore drops intents.
void BackupTxnTest::TestLargeTransactionApplyingOnFollower(ShutdownFollower shutdown_follower) {
  constexpr int kNumKeys = 500;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_enable_load_balancing) = false;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_txn_max_apply_batch_records) = 1;

  ASSERT_OK(WaitForTableLeaders(cluster_.get(), table_->id(), kWaitTimeout * kTimeMultiplier));
  auto followers = ListTableTabletPeers(cluster_.get(), table_->id(), ListPeersFilter::kNonLeaders);
  ASSERT_FALSE(followers.empty());
  for (const auto& peer : followers) {
    ASSERT_RESULT(peer->shared_tablet())->TEST_SleepBeforeApplyIntents(500ms * kTimeMultiplier);
  }

  auto session = CreateSession();
  auto txn = CreateTransaction();
  session->SetTransaction(txn);
  for (int key = 0; key != kNumKeys; ++key) {
    ASSERT_OK(WriteRow(session, key, key, WriteOpType::INSERT, Flush::kFalse));
  }
  ASSERT_OK(session->TEST_Flush());
  ASSERT_OK(txn->CommitFuture().get());

  RegexWaiterLogSink postponed(Format(
      ".*P $0 .*Postpone applying SNAPSHOT_OP.*", followers.front()->permanent_uuid()));
  auto snapshot_id = ASSERT_RESULT(snapshot_util_->CreateSnapshot(table_));
  ASSERT_GT(CountRunningTransactions(), 0) << "Transaction applied before snapshot";
  ASSERT_OK(postponed.WaitFor(kWaitTimeout * kTimeMultiplier));

  if (shutdown_follower) {
    auto uuid = followers.front()->permanent_uuid();
    auto* ts = cluster_->find_tablet_server(uuid);
    auto start = MonoTime::Now();
    ts->Shutdown();
    // Shutdown waits for one delayed batch per tablet, while the rest of the transaction takes a
    // delayed batch per record on each tablet.
    ASSERT_LT(MonoTime::Now() - start, MonoDelta(10s * kTimeMultiplier));
    std::erase_if(followers, [&uuid](const auto& peer) { return peer->permanent_uuid() == uuid; });
    ASSERT_OK(ts->Start());
  }

  for (const auto& peer : followers) {
    ASSERT_RESULT(peer->shared_tablet())->TEST_SleepBeforeApplyIntents(MonoDelta());
  }
  ASSERT_OK(WaitForTableIntentsApplied(cluster_.get(), table_->id()));

  ASSERT_OK(snapshot_util_->RestoreSnapshot(snapshot_id));
  ASSERT_OK(WaitAllReplicasSynchronizedWithLeader(
      cluster_.get(), kWaitTimeout * kTimeMultiplier, RequireLeaderIsReady::kFalse));

  // Each replica restored its own checkpoint, so they must all have the same records.
  ASSERT_NO_FATALS(CheckReplicasMatch());
}

TEST_F(BackupTxnTest, LargeTransactionApplyingOnFollower) {
  TestLargeTransactionApplyingOnFollower(ShutdownFollower::kFalse);
}

// The follower postpones the snapshot operation, so its shutdown does not wait for the apply.
TEST_F(BackupTxnTest, ShutdownFollowerPostponingSnapshot) {
  TestLargeTransactionApplyingOnFollower(ShutdownFollower::kTrue);
}

// While the leader flushes a tablet before applying a snapshot operation, writes after the
// operation wait for the flush, and the snapshot has only the earlier writes.
TEST_F(BackupTxnTest, WritesDuringPostponedSnapshotFlush) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_enable_load_balancing) = false;
  ASSERT_NO_FATALS(WriteData());
  auto leader = ASSERT_RESULT(TabletLeader());
  auto consensus = ASSERT_RESULT(leader->GetRaftConsensus());
  SnapshotFlushInterceptor interceptor(ASSERT_RESULT(leader->shared_tablet()).get());
  auto snapshot_id = ASSERT_RESULT(snapshot_util_->StartSnapshot(table_));
  ASSERT_OK(interceptor.WaitIntercepted(kWaitTimeout * kTimeMultiplier));

  // Enough keys to reach every tablet, the postponing one included.
  constexpr int kNumNewKeys = 100;
  constexpr int kFirstNewKey = 1000;
  TestThreadHolder threads;
  std::atomic<bool> written{false};
  threads.AddThreadFunctor([this, &written] {
    auto txn = CreateTransaction();
    auto session = CreateSession(txn);
    for (int key = kFirstNewKey; key != kFirstNewKey + kNumNewKeys; ++key) {
      ASSERT_OK(WriteRow(session, key, key, WriteOpType::INSERT, Flush::kFalse));
    }
    ASSERT_OK(session->TEST_Flush());
    written = true;
    ASSERT_OK(txn->CommitFuture().get());
  });
  ASSERT_OK(WaitFor([&] {
    return consensus->GetLastReceivedOpId().index > consensus->GetLastAppliedOpId().index + 1;
  }, kWaitTimeout * kTimeMultiplier, "Writes after the snapshot operation"));
  ASSERT_FALSE(ASSERT_RESULT(snapshot_util_->IsSnapshotDone(snapshot_id)));
  ASSERT_FALSE(written.load()) << "Write to the postponing tablet did not wait for the flush";

  interceptor.Release();
  threads.JoinAll();
  ASSERT_OK(snapshot_util_->WaitSnapshotDone(snapshot_id));
  ASSERT_EQ(ASSERT_RESULT(SelectAllRows(CreateSession())).size(), kNumRows + kNumNewKeys);

  ASSERT_OK(snapshot_util_->RestoreSnapshot(snapshot_id));
  ASSERT_NO_FATALS(VerifyData());
  ASSERT_EQ(ASSERT_RESULT(SelectAllRows(CreateSession())).size(), kNumRows);
  ASSERT_NO_FATALS(CheckReplicasMatch());
}

// A failed flush before the apply does not fail the snapshot: the apply flushes again.
TEST_F(BackupTxnTest, FailedFlushBeforeSnapshotApply) {
  ASSERT_NO_FATALS(WriteData());
  auto leader = ASSERT_RESULT(TabletLeader());
  RegexWaiterLogSink failed(Format(
      ".*P $0 .*Failed to prepare checkpoint: .*Injected flush failure.*",
      leader->permanent_uuid()));
  SnapshotFlushInterceptor interceptor(
      ASSERT_RESULT(leader->shared_tablet()).get(), STATUS(IOError, "Injected flush failure"));
  auto snapshot_id = ASSERT_RESULT(snapshot_util_->CreateSnapshot(table_));
  ASSERT_OK(failed.WaitFor(kWaitTimeout * kTimeMultiplier));

  ASSERT_NO_FATALS(WriteData(WriteOpType::UPDATE));
  ASSERT_OK(snapshot_util_->RestoreSnapshot(snapshot_id));
  ASSERT_NO_FATALS(VerifyData());
  ASSERT_NO_FATALS(CheckReplicasMatch());
}

// The leader steps down while it postpones a snapshot operation. The new leader serves writes, and
// the old one applies the operation as a follower once its flush is done.
TEST_F(BackupTxnTest, StepDownWhilePostponingSnapshot) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_enable_load_balancing) = false;
  ASSERT_NO_FATALS(WriteData());
  auto leader = ASSERT_RESULT(TabletLeader());
  const auto tablet_id = leader->tablet_id();
  SnapshotFlushInterceptor interceptor(ASSERT_RESULT(leader->shared_tablet()).get());
  auto snapshot_id = ASSERT_RESULT(snapshot_util_->StartSnapshot(table_));
  ASSERT_OK(interceptor.WaitIntercepted(kWaitTimeout * kTimeMultiplier));

  std::string new_leader_uuid;
  for (const auto& peer : ListTableTabletPeers(cluster_.get(), table_->id())) {
    if (peer->tablet_id() == tablet_id && peer != leader) {
      new_leader_uuid = peer->permanent_uuid();
      break;
    }
  }
  ASSERT_FALSE(new_leader_uuid.empty());
  ASSERT_OK(StepDown(leader, new_leader_uuid, ForceStepDown::kTrue));
  ASSERT_OK(WaitUntilTabletHasLeader(
      cluster_.get(), tablet_id, CoarseMonoClock::Now() + kWaitTimeout * kTimeMultiplier,
      RequireLeaderIsReady::kTrue));
  // The old leader still holds the flush, the new leader serves the writes.
  ASSERT_NO_FATALS(WriteData(WriteOpType::UPDATE));
  ASSERT_NO_FATALS(VerifyData(WriteOpType::UPDATE));

  interceptor.Release();
  ASSERT_OK(snapshot_util_->WaitSnapshotDone(snapshot_id));
  ASSERT_NO_FATALS(CheckReplicasMatch());
  ASSERT_OK(snapshot_util_->RestoreSnapshot(snapshot_id));
  ASSERT_NO_FATALS(VerifyData());
  ASSERT_NO_FATALS(CheckReplicasMatch());
}

// A follower shuts down while its flush before a snapshot apply runs. Shutdown waits for the flush,
// and after the restart bootstrap applies the operation.
TEST_F(BackupTxnTest, RestartFollowerPostponingSnapshotFlush) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_enable_load_balancing) = false;
  ASSERT_NO_FATALS(WriteData());
  auto leader = ASSERT_RESULT(TabletLeader());
  tablet::TabletPeerPtr follower;
  for (const auto& peer : ListTableTabletPeers(cluster_.get(), table_->id())) {
    if (peer->tablet_id() == leader->tablet_id() && peer != leader) {
      follower = peer;
      break;
    }
  }
  ASSERT_NE(follower, nullptr);
  auto* ts = cluster_->find_tablet_server(follower->permanent_uuid());
  auto follower_tablet = ASSERT_RESULT(follower->shared_tablet());
  SnapshotFlushInterceptor interceptor(follower_tablet.get());
  auto snapshot_id = ASSERT_RESULT(snapshot_util_->StartSnapshot(table_));
  ASSERT_OK(interceptor.WaitIntercepted(kWaitTimeout * kTimeMultiplier));
  // The majority applies the operation without the follower.
  ASSERT_OK(snapshot_util_->WaitSnapshotDone(snapshot_id));
  follower.reset();

  TestThreadHolder threads;
  std::atomic<bool> shut_down{false};
  threads.AddThreadFunctor([ts, &shut_down] {
    ts->Shutdown();
    shut_down = true;
  });
  ASSERT_OK(WaitFor([&] {
    return follower_tablet->IsShutdownRequested();
  }, kWaitTimeout * kTimeMultiplier, "Follower tablet shutdown requested"));
  ASSERT_FALSE(shut_down.load()) << "Shutdown did not wait for the flush";
  interceptor.Release();
  threads.JoinAll();
  follower_tablet.reset();

  ASSERT_NO_FATALS(WriteData(WriteOpType::UPDATE));
  ASSERT_OK(ts->Start());
  ASSERT_NO_FATALS(CheckReplicasMatch());
  ASSERT_OK(snapshot_util_->RestoreSnapshot(snapshot_id));
  ASSERT_NO_FATALS(VerifyData());
  ASSERT_NO_FATALS(CheckReplicasMatch());
}

// With a single replica, only the flush completion resumes the apply: no peer responds.
class BackupTxnSingleNodeTest : public BackupTxnTest {
 protected:
  void SetUp() override {
    mini_cluster_opt_.num_tablet_servers = 1;
    BackupTxnTest::SetUp();
  }
};

TEST_F_EX(BackupTxnTest, ResumeAfterFlushWithoutPeers, BackupTxnSingleNodeTest) {
  ASSERT_NO_FATALS(WriteData());
  auto leader = ASSERT_RESULT(TabletLeader());
  auto consensus = ASSERT_RESULT(leader->GetRaftConsensus());
  SnapshotFlushInterceptor interceptor(ASSERT_RESULT(leader->shared_tablet()).get());
  auto snapshot_id = ASSERT_RESULT(snapshot_util_->StartSnapshot(table_));
  ASSERT_OK(interceptor.WaitIntercepted(kWaitTimeout * kTimeMultiplier));

  TestThreadHolder threads;
  threads.AddThreadFunctor([this] {
    ASSERT_NO_FATALS(WriteData(WriteOpType::UPDATE));
  });
  // Writes after the postponed operation are in the log before the flush ends, so their own updates
  // find the apply still postponed, and only the flush completion can resume it.
  ASSERT_OK(WaitFor([&] {
    return consensus->GetLastReceivedOpId().index > consensus->GetLastAppliedOpId().index + 1;
  }, kWaitTimeout * kTimeMultiplier, "Writes after the snapshot operation"));
  interceptor.Release();
  ASSERT_OK(snapshot_util_->WaitSnapshotDone(snapshot_id, 10s * kTimeMultiplier));
  threads.JoinAll();
  ASSERT_NO_FATALS(VerifyData(WriteOpType::UPDATE));

  ASSERT_OK(snapshot_util_->RestoreSnapshot(snapshot_id));
  ASSERT_NO_FATALS(VerifyData());
}

// After a restart, the transaction loader adds the transactions from the intents DB in the
// background, and a participant learns that one committed only from its APPLY. The leader must not
// submit the snapshot operation before the APPLY of a transaction committed at or before the
// snapshot hybrid time, even if that transaction is not loaded yet, because restore drops intents.
void BackupTxnTest::TestCommittedTransactionNotLoadedAfterRestart(UsePitr use_pitr) {
  const auto kLoadDelay = 12s * kTimeMultiplier;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_enable_load_balancing) = false;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_transaction_resend_applying_interval_usec) = 1000000;
  // A retry of the snapshot RPC would add another snapshot operation, which could follow the APPLY.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_master_ts_rpc_timeout_ms) =
      narrow_cast<int32_t>(ToMilliseconds(kLoadDelay * 3));
  // So that every leader gets the snapshot request before the APPLY.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_max_concurrent_snapshot_rpcs) = 0;

  auto schedule_id = SnapshotScheduleId::Nil();
  if (use_pitr) {
    // With this interval, the restore has to create a snapshot.
    schedule_id = ASSERT_RESULT(snapshot_util_->CreateSchedule(
        table_, kTableName.namespace_type(), kTableName.namespace_name(), WaitSnapshot::kTrue,
        1h, 20h));
  }

  // The transaction commits, but its participants do not get APPLY.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_disable_apply_committed_transactions) = true;
  ASSERT_NO_FATALS(WriteData());
  ASSERT_GT(CountRunningTransactions(), 0);
  // So that participants get the transaction from the loader, not from WAL replay.
  ASSERT_OK(cluster_->FlushTablets());

  // Hold the loaders until the leaders are checked, since elections can outlast kLoadDelay.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_inject_load_transaction_delay_ms) =
      std::numeric_limits<int32_t>::max();
  const auto restart_start = CoarseMonoClock::Now();
  ShutdownAllTServers(cluster_.get());
  for (size_t i = 0; i != cluster_->num_tablet_servers(); ++i) {
    ASSERT_OK(cluster_->mini_tablet_server(i)->Start(tserver::WaitTabletsBootstrapped::kFalse));
  }
  ASSERT_OK(WaitForTableLeaders(cluster_.get(), table_->id(), kWaitTimeout * kTimeMultiplier));
  size_t loading_leaders = 0;
  for (const auto& peer :
       ListTableTabletPeers(cluster_.get(), table_->id(), ListPeersFilter::kLeaders)) {
    auto tablet = ASSERT_RESULT(peer->shared_tablet());
    if (!tablet->transaction_participant()->AllTransactionsLoaded()) {
      ++loading_leaders;
    }
  }
  ASSERT_GT(loading_leaders, 0) << "Transactions loaded before the snapshot";
  // The loaders finish kLoadDelay from now.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_inject_load_transaction_delay_ms) = narrow_cast<int32_t>(
      ToMilliseconds(CoarseMonoClock::Now() - restart_start + kLoadDelay));

  // The coordinator resends APPLY within a second after the leader gets the snapshot request, so
  // without the fix the leader submits the snapshot operation first.
  SyncPointScope sync_point;
  sync_point->SetCallBack("TabletServiceBackupImpl::TabletSnapshotOp:ResolveIntents", [](void*) {
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_disable_apply_committed_transactions) = false;
  });
  sync_point->EnableProcessing();

  if (use_pitr) {
    ASSERT_OK(snapshot_util_->RestoreSnapshotSchedule(
        schedule_id, cluster_->mini_tablet_server(0)->server()->Clock()->Now()));
  } else {
    auto snapshot_id = ASSERT_RESULT(snapshot_util_->StartSnapshot(table_));
    ASSERT_OK(snapshot_util_->WaitSnapshotDone(snapshot_id, kLoadDelay * 3));
    // So that the APPLY cannot follow the restore and write the transaction again.
    ASSERT_OK(WaitForTableIntentsApplied(cluster_.get(), table_->id(), kLoadDelay * 3));
    ASSERT_OK(snapshot_util_->RestoreSnapshot(snapshot_id));
  }
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_inject_load_transaction_delay_ms) = 0;

  ASSERT_NO_FATALS(VerifyData());
}

TEST_F(BackupTxnTest, CommittedTransactionNotLoadedAfterRestart) {
  TestCommittedTransactionNotLoadedAfterRestart(UsePitr::kFalse);
}

TEST_F(BackupTxnTest, CommittedTransactionNotLoadedAfterRestartPitr) {
  TestCommittedTransactionNotLoadedAfterRestart(UsePitr::kTrue);
}

void BackupTxnTest::TestDeleteTable(bool restart_masters) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_unresponsive_ts_rpc_timeout_ms) = 1000;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_snapshot_coordinator_poll_interval_ms) = 2500 * kTimeMultiplier;

  ASSERT_NO_FATALS(WriteData());

  ShutdownAllTServers(cluster_.get());
  TxnSnapshotId snapshot_id = ASSERT_RESULT(snapshot_util_->StartSnapshot(table_));

  std::this_thread::sleep_for(FLAGS_unresponsive_ts_rpc_timeout_ms * 1ms + 1s);
  ASSERT_OK(snapshot_util_->VerifySnapshot(snapshot_id, SysSnapshotEntryPB::CREATING,
                                           table_.table()->GetPartitionCount()));

  ASSERT_OK(client_->DeleteTable(kTableName, false));

  if (restart_masters) {
    ShutdownAllMasters(cluster_.get());
  }

  ASSERT_OK(StartAllTServers(cluster_.get()));

  if (restart_masters) {
    ASSERT_OK(StartAllMasters(cluster_.get()));
    ASSERT_OK(WaitUntilMasterHasLeader(cluster_.get(), 5s * kTimeMultiplier));
  }

  ASSERT_OK(snapshot_util_->WaitSnapshotInState(snapshot_id, SysSnapshotEntryPB::FAILED,
                                                5s * kTimeMultiplier));
}

TEST_F(BackupTxnTest, DeleteTable) {
  TestDeleteTable(/* restart_masters= */ false);
}

TEST_F(BackupTxnTest, DeleteTableWithMastersRestart) {
  TestDeleteTable(/* restart_masters= */ true);
}

} // namespace client
} // namespace yb
