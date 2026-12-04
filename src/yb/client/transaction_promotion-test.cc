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

#include <future>

#include <gmock/gmock.h>

#include "yb/client/session.h"
#include "yb/client/transaction.h"
#include "yb/client/transaction_manager.h"
#include "yb/client/txn-test-base.h"
#include "yb/client/yb_table_name.h"

#include "yb/common/common_net.pb.h"
#include "yb/common/transaction.h"
#include "yb/common/transaction-test-util.h"

#include "yb/docdb/docdb.h"

#include "yb/integration-tests/mini_cluster.h"

#include "yb/tablet/cleanup_aborts_task.h"
#include "yb/tablet/tablet.h"
#include "yb/tablet/tablet_bootstrap_if.h"
#include "yb/tablet/tablet_metadata.h"
#include "yb/tablet/tablet_peer.h"
#include "yb/tablet/transaction_participant.h"

#include "yb/rpc/rpc.h"

#include "yb/tserver/mini_tablet_server.h"
#include "yb/tserver/tablet_server.h"
#include "yb/tserver/tablet_server_options.h"

#include "yb/gutil/casts.h"
#include "yb/gutil/dynamic_annotations.h"
#include "yb/util/async_util.h"
#include "yb/util/backoff_waiter.h"
#include "yb/util/status_format.h"
#include "yb/util/sync_point.h"
#include "yb/util/tsan_util.h"

using namespace std::literals;

DECLARE_bool(TEST_check_broadcast_address);
DECLARE_bool(TEST_consider_all_local_transaction_tables_local);
DECLARE_bool(TEST_disable_flush_on_shutdown);
DECLARE_bool(TEST_disable_proactive_txn_cleanup_on_abort);
DECLARE_bool(TEST_pause_sending_txn_status_requests);
DECLARE_bool(TEST_simulate_failing_heartbeats_to_old_status_tablet);
DECLARE_bool(auto_promote_nonlocal_transactions_to_global);
DECLARE_int32(replication_factor);
DECLARE_int64(transaction_abort_check_interval_ms);
DECLARE_int32(TEST_delay_rollback_heartbeat_response_ms);
DECLARE_string(placement_cloud);
DECLARE_string(placement_region);
DECLARE_string(placement_zone);

namespace yb {
namespace client {

// Whether StartAndPromoteTransaction waits for the promoted transaction to be retired at its old
// status tablet. Transactions whose heartbeats to the old status tablet are failing stay registered
// there until commit or abort, so such tests must not wait.
YB_STRONGLY_TYPED_BOOL(WaitForOldTxnAbort);

class TransactionPromotionTest : public TransactionTestBase<MiniCluster> {
 protected:
  static constexpr auto kLocalTxnTable = "transactions_local";

  virtual size_t NumTabletServers() const { return 1; }

  void SetUp() override {
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_consider_all_local_transaction_tables_local) = true;
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_auto_promote_nonlocal_transactions_to_global) = true;

    // MiniCluster puts every tserver in its own region, which would make a multi-replica tablet
    // non-local and promote the transaction on its first write. So start with one tserver, add
    // the rest with its placement, and only then create the table.
    // The broadcast address check blocks private addresses between servers that the default
    // placement puts in different clouds, which the shared placement here does not match.
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_check_broadcast_address) = NumTabletServers() == 1;
    this->mini_cluster_opt_.num_tablet_servers = 1;
    create_table_ = NumTabletServers() == 1;
    SetNumTablets(1);

    TransactionTestBase<MiniCluster>::SetUp();

    auto* opts = cluster_->mini_tablet_server(0)->options();
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_placement_cloud) = opts->placement_cloud();
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_placement_region) = opts->placement_region();
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_placement_zone) = opts->placement_zone();

    if (NumTabletServers() > 1) {
      for (size_t i = 1; i != NumTabletServers(); ++i) {
        auto ts_opts = ASSERT_RESULT(tserver::TabletServerOptions::CreateTabletServerOptions());
        ts_opts.SetPlacement(
            opts->placement_cloud(), opts->placement_region(), opts->placement_zone());
        ASSERT_OK(cluster_->AddTabletServer(ts_opts));
      }
      ASSERT_OK(cluster_->WaitForTabletServerCount(NumTabletServers()));
      ANNOTATE_UNPROTECTED_WRITE(FLAGS_replication_factor) =
          narrow_cast<int32_t>(NumTabletServers());
      CreateTable();
    }

    CreateLocalStatusTable();
  }

  void CreateLocalStatusTable() {
    auto version = transaction_manager_->GetLoadedStatusTabletsVersion();
    const auto num_replicas = narrow_cast<int32_t>(NumTabletServers());

    ReplicationInfoPB replication_info;
    auto* replicas = replication_info.mutable_live_replicas();
    replicas->set_num_replicas(num_replicas);
    auto* block = replicas->add_placement_blocks();
    auto* opts = cluster_->mini_tablet_server(0)->options();
    auto* cloud_info = block->mutable_cloud_info();
    cloud_info->set_placement_cloud(opts->placement_cloud());
    cloud_info->set_placement_region(opts->placement_region());
    cloud_info->set_placement_zone(opts->placement_zone());
    block->set_min_num_replicas(num_replicas);
    ASSERT_OK(client_->CreateTransactionsStatusTable(kLocalTxnTable, &replication_info));

    // The client-side transaction manager refreshes its status-tablet cache only on demand, so
    // force a reload to pick up the newly created local table.
    ASSERT_OK(WaitFor(
        [this, version]() -> Result<bool> {
          Synchronizer sync;
          transaction_manager_->UpdateTransactionTablesVersion(
              version + 1, sync.AsStdStatusCallback());
          RETURN_NOT_OK(sync.Wait());
          return transaction_manager_->GetLoadedStatusTabletsVersion() > version;
        },
        15s * kTimeMultiplier, "local status tablets loaded"));
  }

  Result<tablet::TabletPeerPtr> LeaderPeer() {
    tablet::TabletPeerPtr result;
    RETURN_NOT_OK(WaitFor([this, &result] {
      for (const auto& peer : ListTabletPeers(cluster_.get(), ListPeersFilter::kLeaders)) {
        auto tablet_ptr = peer->shared_tablet_maybe_null();
        if (tablet_ptr && tablet_ptr->metadata()->table_name() == table_.name().table_name()) {
          result = peer;
          return true;
        }
      }
      return false;
    }, 15s * kTimeMultiplier, "leader peer for kv table"));
    return result;
  }

  struct PromotedTxn {
    YBTransactionPtr transaction;
    TabletId old_status_tablet;
    TabletId new_status_tablet;
  };

  Result<PromotedTxn> StartAndPromoteTransaction(
      WaitForOldTxnAbort wait_for_old_txn_abort = WaitForOldTxnAbort::kTrue) {
    auto txn = std::make_shared<YBTransaction>(
        &transaction_manager_.value(), TransactionFullLocality::RegionLocal());
    RETURN_NOT_OK(txn->Init(IsolationLevel::SNAPSHOT_ISOLATION));
    auto session = CreateSession(txn);
    RETURN_NOT_OK(ResultToStatus(WriteRow(session, /*key=*/1, /*value=*/1)));

    auto old_status_tablet = VERIFY_RESULT(txn->metadata()).status_tablet;
    LOG(INFO) << "Status tablet before promotion: " << old_status_tablet;

    RETURN_NOT_OK(txn->EnsureGlobal());
    if (wait_for_old_txn_abort) {
      RETURN_NOT_OK(WaitFor([&txn] { return txn->OldTransactionAborted(); },
                            15s * kTimeMultiplier, "old status tablet aborted"));
    } else {
      // metadata() only succeeds once the transaction is registered at its new status tablet, so
      // this also covers the transaction becoming usable again after promotion.
      RETURN_NOT_OK(WaitFor([&txn, &old_status_tablet] {
        auto metadata = txn->metadata();
        return metadata.ok() && metadata->status_tablet != old_status_tablet;
      }, 15s * kTimeMultiplier, "promoted to global status tablet"));
    }

    auto new_status_tablet = VERIFY_RESULT(txn->metadata()).status_tablet;
    LOG(INFO) << "Status tablet after promotion: " << new_status_tablet;
    CHECK_NE(old_status_tablet, new_status_tablet)
        << "status tablet did not change after promotion";
    return PromotedTxn{std::move(txn), std::move(old_status_tablet), std::move(new_status_tablet)};
  }


  struct RestartInfo {
    bool graceful;
    bool flush_past_promoted = false;
    bool flush_intents = true;
  };

  void TestRestartsMidTransaction(std::initializer_list<const RestartInfo> restarts) {
    DisableTransactionTimeout();
    SetIsolationLevel(IsolationLevel::SNAPSHOT_ISOLATION);

    auto t = ASSERT_RESULT(StartAndPromoteTransaction());

    for (const auto& restart : restarts) {
      if (restart.flush_past_promoted) {
        LOG(INFO) << "Performing flush past PROMOTING op";

        auto peer = ASSERT_RESULT(LeaderPeer());
        auto tablet = ASSERT_RESULT(peer->shared_tablet());

        // Upper bound for the PROMOTING op's index, captured before the k=2 write.
        auto promoted_op_id = peer->GetLatestLogEntryOpId();

        // Unrelated write on the same tablet, so that after regular DB flush, we can move past the
        // PROMOTED op.
        ASSERT_OK(WriteRow(CreateSession(), /*key=*/2, /*value=*/2));
        ASSERT_OK(tablet->Flush(
            tablet::FlushMode::kSync,
            restart.flush_intents ? tablet::FlushFlags::kAllDbs : tablet::FlushFlags::kRegular,
            rocksdb::FlushReason::kTestOnly));
        ASSERT_OK(WaitFor([&] -> Result<bool> {
          auto persistent_state = VERIFY_RESULT(tablet->GetPersistentState());
          return persistent_state.regular.index >= promoted_op_id.index;
        }, 15s * kTimeMultiplier, "regular frontier passed the PROMOTING op"));
      }

      ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_disable_flush_on_shutdown) = !restart.graceful;
      auto* mini_ts = cluster_->mini_tablet_server(0);
      mini_ts->Shutdown();
      // This pause flag busy-waits a participant thread with no shutdown check, so it must not be
      // held across a shutdown (that wedges the tserver's restart).
      ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_pause_sending_txn_status_requests) = true;
      ASSERT_OK(mini_ts->Start());
      ASSERT_OK(mini_ts->WaitStarted());

      auto peer = ASSERT_RESULT(LeaderPeer());
      auto tablet = ASSERT_RESULT(peer->shared_tablet());
      auto* participant = tablet->transaction_participant();

      auto status_tablet = ASSERT_RESULT(participant->FindStatusTablet(t.transaction->id()));
      ASSERT_TRUE(status_tablet.has_value());
      EXPECT_EQ(t.new_status_tablet, *status_tablet)
          << "Reloaded transaction reverted to the OLD (aborted) status tablet - the PROMOTING op "
          << "was skipped by the replay gate and no durable state carries the new location.";

      ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_pause_sending_txn_status_requests) = false;

      LOG(INFO) << "DocDB dump:\n" << tablet->TEST_DocDBDumpStr(docdb::IncludeIntents::kTrue);
    }

    ASSERT_OK(t.transaction->CommitFuture().get());

    VERIFY_ROW(CreateSession(), 1, 1);

    ASSERT_OK(WaitFor(
        [this] { return CountIntents(cluster_.get()) == 0; },
        15s * kTimeMultiplier, "all intents cleaned up"));
  }
};

TEST_F(TransactionPromotionTest, MidTransactionRestartReplayPromotedOp) {
  ASSERT_NO_FATALS(TestRestartsMidTransaction({
      { .graceful  = true },
  }));
}

TEST_F(TransactionPromotionTest, MidTransactionRestartSkipPromotedOp) {
  ASSERT_NO_FATALS(TestRestartsMidTransaction({
      { .graceful = true, .flush_past_promoted = true },
  }));
}

TEST_F(TransactionPromotionTest, MidTransactionCrashFlushRegularSkipPromotedOp) {
  ASSERT_NO_FATALS(TestRestartsMidTransaction({
      { .graceful = false, .flush_past_promoted = true, .flush_intents = false },
  }));
}

TEST_F(TransactionPromotionTest, MidTransactionCrashFlushAllSkipPromotedOp) {
  ASSERT_NO_FATALS(TestRestartsMidTransaction({
      { .graceful = false, .flush_past_promoted = true, .flush_intents = true },
  }));
}

TEST_F(TransactionPromotionTest, MidTransactionMultipleCrashSkipPromotedOp) {
  ASSERT_NO_FATALS(TestRestartsMidTransaction({
      { .graceful = false },
      { .graceful = false, .flush_past_promoted = true },
      { .graceful = false },
  }));
}

TEST_F(TransactionPromotionTest, PromotedTransactionIntentsReadableForCDC) {
  auto t = ASSERT_RESULT(StartAndPromoteTransaction());
  auto peer = ASSERT_RESULT(LeaderPeer());
  auto tablet = ASSERT_RESULT(peer->shared_tablet());

  std::vector<docdb::IntentKeyValueForCDC> intents;
  docdb::ApplyTransactionState stream_state;
  ASSERT_OK(tablet->GetIntentsForCDC(
      t.transaction->id(), SubtxnSet(), &intents, &stream_state));
  EXPECT_GT(intents.size(), 0)
      << "CDC intents fetch returned nothing for a promoted transaction's provisional write";

  ASSERT_OK(t.transaction->CommitFuture().get());
}

// A promoted transaction whose old status tablet heartbeats are failing stays registered at both,
// so a savepoint rollback sends a heartbeat to each and returns the old one's failure once both
// complete.
TEST_F(TransactionPromotionTest, RollbackWithHeartbeatInFlight) {
  DisableTransactionTimeout();
  // Disable periodic heartbeats so rpcs() occupancy reflects only the rollback heartbeat RPCs this
  // test cares about. (CREATED and PROMOTED heartbeats used during promotion are still sent.)
  SetDisableHeartbeatInTests(true);
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_simulate_failing_heartbeats_to_old_status_tablet) = true;

  auto t = ASSERT_RESULT(StartAndPromoteTransaction(WaitForOldTxnAbort::kFalse));
  auto& txn = t.transaction;

  auto sub_txn_id = txn->IncrementAndGetSubTransactionId();
  ASSERT_OK(WriteRow(CreateSession(txn), /*key=*/2, /*value=*/2));

  auto& rpcs = transaction_manager_->rpcs();
  ASSERT_OK(WaitFor([&rpcs] { return rpcs.TEST_NumActiveCalls() == 0; },
                    15s * kTimeMultiplier, "promotion rpcs completed"));

  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_delay_rollback_heartbeat_response_ms) =
      5000 * kTimeMultiplier;

  auto rollback = std::async(std::launch::async, [&txn, sub_txn_id] {
    return txn->RollbackToSubTransaction(sub_txn_id, TransactionRpcDeadline());
  });
  // The old status tablet's failure is injected without an rpc, so the registered call is the
  // heartbeat to the new status tablet.
  ASSERT_OK(WaitFor([&rpcs] { return rpcs.TEST_NumActiveCalls() == 1; },
                    5s * kTimeMultiplier, "rollback heartbeat to new status tablet in flight"));

  // TimedOut is the status injected for the old status tablet, so it also confirms the transaction
  // was still registered there.
  auto status = rollback.get();
  ASSERT_TRUE(status.IsTimedOut()) << status;

  txn.reset();
  ASSERT_EQ(rpcs.TEST_NumActiveCalls(), 0)
      << "transaction destroyed with a rollback heartbeat rpc still registered";
}

namespace {

// Record cleanup decisions without allowing this component test to delete any intents.
class MockIntentApplier final : public tablet::TransactionIntentApplier {
 public:
  MOCK_METHOD(Status, WriteTransactionMetadataUpdate,
              (OpId, HybridTime, Slice, const LWTransactionMetadataPB&), (override));
  MOCK_METHOD(docdb::ApplyTransactionState, ApplyIntents,
              (const tablet::TransactionApplyData&), (override));
  MOCK_METHOD(Status, RemoveIntents,
              (const tablet::RemoveIntentsData&, tablet::RemoveReason, const TransactionId&),
              (override));
  MOCK_METHOD(Status, RemoveIntents,
              (const tablet::RemoveIntentsData&, tablet::RemoveReason, const TransactionIdSet&),
              (override));
  MOCK_METHOD(Status, WritePostApplyMetadata, (std::span<const PostApplyTransactionMetadata>),
              (override));
  MOCK_METHOD(Status, RemoveAdvisoryLocks, (const TransactionId&, rocksdb::DirectWriteHandler&),
              (override));
  MOCK_METHOD(Status, RemoveAdvisoryLock,
              (const TransactionId&, const Slice&, const dockv::IntentTypeSet&,
               rocksdb::DirectWriteHandler&), (override));
  MOCK_METHOD(HybridTime, ApplierSafeTime, (HybridTime, CoarseTimePoint), (override));
  MOCK_METHOD(void, MinRunningHybridTimeSatisfied, (), (override));
};

class CleanupStatusManager : public TransactionStatusManagerMock {
 public:
  const TransactionId moved = TransactionId::GenerateRandom();
  const TransactionId aborted = TransactionId::GenerateRandom();
  const TransactionId orphan = TransactionId::GenerateRandom();
  const TransactionId committed = TransactionId::GenerateRandom();
  const TransactionId lookup_error = TransactionId::GenerateRandom();
  bool promotion_applied = false;
  size_t status_tablet_lookups = 0;
  TransactionIdSet checked_before_promotion;

  void RequestStatusAt(const StatusRequest& request) override {
    if (!promotion_applied) {
      checked_before_promotion.insert(*request.id);
    }
    if (*request.id == orphan) {
      request.callback(STATUS(NotFound, "No local transaction"));
      return;
    }
    const bool pending = promotion_applied && *request.id == moved;
    request.callback(TransactionStatusResult{
        pending ? TransactionStatus::PENDING : TransactionStatus::ABORTED, request.read_ht, {},
        pending ? "new" : "old"});
  }

  // The orphan is the only candidate this participant does not track.
  std::optional<TransactionLocalState> LocalTxnData(const TransactionId& id) override {
    if (id == orphan) {
      return std::nullopt;
    }
    return TransactionLocalState{
        .commit_ht = promotion_applied && id == committed ? HybridTime::kInitial
                                                          : HybridTime::kInvalid,
        .aborted_subtxn_set = {}};
  }

  HybridTime LocalCommitTime(const TransactionId& id) override {
    const auto local_state = LocalTxnData(id);
    return local_state ? local_state->commit_ht : HybridTime::kInvalid;
  }

  Result<std::optional<TabletId>> FindStatusTablet(const TransactionId& id) override {
    ++status_tablet_lookups;
    if (id == lookup_error) {
      return STATUS(Aborted, "Participant is shutting down");
    }
    return promotion_applied && id == moved ? std::make_optional<TabletId>("new") : std::nullopt;
  }
};

}  // namespace

TEST_F(TransactionPromotionTest, CompactionCleanupRechecksPromotedCandidate) {
  const auto peer = ASSERT_RESULT(LeaderPeer());
  CleanupStatusManager statuses;
  MockIntentApplier applier;
  const TransactionIdSet candidates{
      statuses.moved, statuses.aborted, statuses.orphan, statuses.committed, statuses.lookup_error};
  const std::string prefix = "cleanup test: ";
  tablet::CleanupAbortsTask task(
      &applier, TransactionIdSet(candidates), peer.get(), &statuses, nullptr, prefix);

  EXPECT_CALL(applier, ApplierSafeTime(testing::_, testing::_))
      .WillOnce(testing::Return(HybridTime::kInvalid))
      .WillOnce(testing::ReturnArg<0>());
  TransactionIdSet removed;
  EXPECT_CALL(applier, RemoveIntents(testing::_, tablet::RemoveReason::kCleanupAborts,
                                     testing::A<const TransactionIdSet&>()))
      .WillOnce([&](const auto&, auto, const TransactionIdSet& ids) {
        removed = ids;
        return Status::OK();
      });

  task.Run();
  ASSERT_EQ(statuses.checked_before_promotion, candidates);
  ASSERT_TRUE(removed.empty());
  statuses.promotion_applied = true;
  // Resume the same task, not a new compaction with a freshly filtered candidate set.
  task.Run();
  const TransactionIdSet expected{statuses.aborted, statuses.orphan};
  EXPECT_EQ(removed, expected);
  // Neither the untracked orphan nor the locally committed transaction needs the lookup.
  EXPECT_EQ(statuses.status_tablet_lookups, 3);
}

TEST_F(TransactionPromotionTest, CompactionCleanupSkipsEmptyRemovalBatch) {
  const auto peer = ASSERT_RESULT(LeaderPeer());
  CleanupStatusManager statuses;
  MockIntentApplier applier;
  const std::string prefix = "cleanup test: ";
  tablet::CleanupAbortsTask task(
      &applier, {statuses.moved}, peer.get(), &statuses, nullptr, prefix);
  EXPECT_CALL(applier, ApplierSafeTime(testing::_, testing::_))
      .WillOnce([&](HybridTime min_time, CoarseTimePoint) {
        statuses.promotion_applied = true;
        return min_time;
      });
  EXPECT_CALL(applier, RemoveIntents(testing::_, tablet::RemoveReason::kCleanupAborts,
                                     testing::A<const TransactionIdSet&>())).Times(0);
  task.Run();
}

class TransactionPromotionRF3Test : public TransactionPromotionTest {
 protected:
  size_t NumTabletServers() const override { return 3; }

  enum class Outcome { kCommit, kAbort };
  void CheckLaggingFollower(Outcome outcome);

  const std::string& TabletServerUuid(size_t idx) {
    return cluster_->mini_tablet_server(idx)->server()->permanent_uuid();
  }

  Result<size_t> TabletServerIndex(const std::string& uuid) {
    for (size_t i = 0; i != cluster_->num_tablet_servers(); ++i) {
      if (TabletServerUuid(i) == uuid) {
        return i;
      }
    }
    return STATUS_FORMAT(NotFound, "Unknown tablet server $0", uuid);
  }

  Result<size_t> LeaderIndex(const TabletId& tablet_id) {
    auto leader = VERIFY_RESULT(GetLeaderPeerForTablet(cluster_.get(), tablet_id));
    return TabletServerIndex(leader->permanent_uuid());
  }

  Status MoveLeader(const TabletId& tablet_id, size_t target_idx) {
    auto leader = VERIFY_RESULT(GetLeaderPeerForTablet(cluster_.get(), tablet_id));
    const auto& target_uuid = TabletServerUuid(target_idx);
    if (leader->permanent_uuid() == target_uuid) {
      return Status::OK();
    }
    RETURN_NOT_OK(StepDown(leader, target_uuid, ForceStepDown::kTrue));
    return WaitFor(
        [this, &tablet_id, target_idx] {
          // There is no leader while the election runs.
          auto leader_idx = LeaderIndex(tablet_id);
          return leader_idx.ok() && *leader_idx == target_idx;
        },
        15s * kTimeMultiplier, Format("Leader of $0 moved to ts-$1", tablet_id, target_idx));
  }

  std::vector<tablet::TabletPeerPtr> TabletPeers(const TabletId& tablet_id) {
    std::vector<tablet::TabletPeerPtr> result;
    for (auto& peer : ListTabletPeers(cluster_.get(), ListPeersFilter::kAll)) {
      if (peer->tablet_id() == tablet_id) {
        result.push_back(std::move(peer));
      }
    }
    return result;
  }
};

// A follower participant switches to the new status tablet only when it applies the PROMOTING op,
// but the client aborts the transaction on the old status tablet as soon as the participant leader
// acknowledges PROMOTING, which takes only a majority. A follower that has not applied PROMOTING
// yet gets ABORTED from the old status tablet in its abort check and removes the transaction with
// its intents, then skips the APPLY of the committed transaction.
// https://github.com/yugabyte/yugabyte-db/issues/35417
void TransactionPromotionRF3Test::CheckLaggingFollower(Outcome outcome) {
  DisableTransactionTimeout();
  if (outcome == Outcome::kAbort) {
    // Otherwise the client's direct cleanup can mask a participant stuck on OLD's abort.
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_disable_proactive_txn_cleanup_on_abort) = true;
  }
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_transaction_abort_check_interval_ms) = 100;
  SetIsolationLevel(IsolationLevel::SNAPSHOT_ISOLATION);

  constexpr size_t kStatusLeaderIdx = 0;
  constexpr size_t kParticipantLeaderIdx = 1;
  constexpr size_t kFollowerIdx = 2;

  const auto tablet_id = ASSERT_RESULT(LeaderPeer())->tablet_id();
  ASSERT_OK(MoveLeader(tablet_id, kParticipantLeaderIdx));

  auto txn = std::make_shared<YBTransaction>(
      &transaction_manager_.value(), TransactionFullLocality::RegionLocal());
  ASSERT_OK(txn->Init(IsolationLevel::SNAPSHOT_ISOLATION));
  ASSERT_OK(WriteRow(CreateSession(txn), /*key=*/1, /*value=*/1));
  const auto old_status_tablet = ASSERT_RESULT(txn->metadata()).status_tablet;
  LOG(INFO) << "Status tablet before promotion: " << old_status_tablet;
  ASSERT_OK(MoveLeader(old_status_tablet, kStatusLeaderIdx));

  auto peers = TabletPeers(tablet_id);
  ASSERT_EQ(peers.size(), NumTabletServers());
  tablet::TabletPeerPtr leader;
  tablet::TabletPeerPtr follower;
  for (const auto& peer : peers) {
    if (peer->permanent_uuid() == TabletServerUuid(kParticipantLeaderIdx)) {
      leader = peer;
    } else if (peer->permanent_uuid() == TabletServerUuid(kFollowerIdx)) {
      follower = peer;
    }
  }
  ASSERT_NE(leader, nullptr);
  ASSERT_NE(follower, nullptr);

  auto follower_tablet = ASSERT_RESULT(follower->shared_tablet());
  auto* follower_participant = follower_tablet->transaction_participant();

  ASSERT_OK(WaitFor(
      [&] -> Result<bool> {
        return VERIFY_RESULT(follower_participant->FindStatusTablet(txn->id())) ==
               old_status_tablet;
      },
      15s * kTimeMultiplier, "Follower registered the transaction"));

  // Break connectivity between participant leader and follower. The status tablet leader is still
  // connected to everyone, so we have the majority needed to replicate the transaction status
  // location update, and every tserver is able to receive the old status transaction abort.
  ASSERT_OK(BreakConnectivity(cluster_.get(), kParticipantLeaderIdx, kFollowerIdx));
  ASSERT_OK(txn->EnsureGlobal());
  ASSERT_OK(WaitFor(
      [&txn] { return txn->OldTransactionAborted(); }, 15s * kTimeMultiplier,
      "Old status tablet aborted"));
  const auto new_status_tablet = ASSERT_RESULT(txn->metadata()).status_tablet;
  LOG(INFO) << "Status tablet after promotion: " << new_status_tablet;
  ASSERT_NE(old_status_tablet, new_status_tablet);

  ASSERT_OK(WaitFor(
      [&] -> Result<bool> {
        return !VERIFY_RESULT(follower_participant->FindStatusTablet(txn->id())).has_value();
      },
      5s * kTimeMultiplier, "Follower took the old status tablet's abort"));

  SyncPoint::GetInstance()->LoadDependency(
      {{"TransactionParticipant::Impl::ProcessRemoveQueueUnlocked:cleared",
        "Wait for remove queue clear"}});
  SyncPoint::GetInstance()->EnableProcessing();
  ASSERT_OK(SetupConnectivity(
      cluster_.get(), kParticipantLeaderIdx, kFollowerIdx, Connectivity::kOn));
  ASSERT_OK(WaitFor(
      [&] {
        return follower->GetLatestLogEntryOpId().index >= leader->GetLatestLogEntryOpId().index;
      },
      30s * kTimeMultiplier, "Follower caught up"));
  // Let the follower apply PROMOTING and run its remove queue before APPLY arrives.
  TEST_SYNC_POINT("Wait for remove queue clear");
  ASSERT_EQ(ASSERT_RESULT(follower_participant->FindStatusTablet(txn->id())), new_status_tablet);
  LOG(INFO) << "Running transactions on the follower before commit: "
            << follower_participant->GetNumRunningTransactions();

  if (outcome == Outcome::kCommit) {
    ASSERT_OK(txn->CommitFuture().get());
    VERIFY_ROW(CreateSession(), 1, 1);
  } else {
    // Check the provisional write itself, not just the presence of transaction metadata.
    std::vector<docdb::IntentKeyValueForCDC> intents;
    docdb::ApplyTransactionState apply_state;
    ASSERT_OK(follower_tablet->GetIntentsForCDC(txn->id(), SubtxnSet(), &intents, &apply_state));
    ASSERT_FALSE(intents.empty());
    txn->Abort();
  }

  ASSERT_OK(WaitFor(
      [&]-> Result<bool> {
        const auto leader_index = leader->GetLatestLogEntryOpId().index;
        for (const auto& peer : peers) {
          if (peer->GetLatestLogEntryOpId().index < leader_index) {
            return false;
          }
          auto tablet = VERIFY_RESULT(peer->shared_tablet());
          if (tablet->transaction_participant()->GetNumRunningTransactions() != 0 ||
              VERIFY_RESULT(tablet->CountIntents()) != 0) {
            return false;
          }
        }
        return true;
      },
      30s * kTimeMultiplier, "Transaction and intents retired on all peers"));
  if (outcome == Outcome::kAbort) {
    const auto row = SelectRow(CreateSession(), 1);
    ASSERT_FALSE(row.ok());
    ASSERT_TRUE(row.status().IsNotFound()) << row.status();
  }

  const auto leader_dump = ASSERT_RESULT(leader->shared_tablet())->TEST_DocDBDumpStr();
  LOG(INFO) << "Leader DocDB:\n" << leader_dump;
  for (const auto& peer : peers) {
    const auto peer_dump = ASSERT_RESULT(peer->shared_tablet())->TEST_DocDBDumpStr();
    EXPECT_EQ(leader_dump, peer_dump) << "Peer " << peer->permanent_uuid() << " diverged";
  }
}

TEST_F(TransactionPromotionRF3Test, LaggingFollowerAppliesPromotedTransaction) {
  CheckLaggingFollower(Outcome::kCommit);
}

TEST_F(TransactionPromotionRF3Test, LaggingFollowerCleansGenuineAbortAfterPromotion) {
  CheckLaggingFollower(Outcome::kAbort);
}

}  // namespace client
}  // namespace yb
