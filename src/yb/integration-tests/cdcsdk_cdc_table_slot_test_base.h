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

// The helpers of the tests of the slots of the CDC table and of the layers above it.

#pragma once

#include <atomic>
#include <optional>
#include <string>
#include <tuple>
#include <vector>

#include "yb/cdc/cdc_service.proxy.h"
#include "yb/cdc/cdc_state_table.h"

#include "yb/common/hybrid_time.h"
#include "yb/common/opid.h"
#include "yb/common/transaction.pb.h"

#include "yb/consensus/consensus.messages.h"
#include "yb/consensus/log.h"
#include "yb/consensus/log_reader.h"

#include "yb/integration-tests/cdcsdk_cdc_table_scope_test_base.h"

#include "yb/master/catalog_entity_info.h"
#include "yb/master/catalog_manager.h"
#include "yb/master/master.h"
#include "yb/master/master_defaults.h"
#include "yb/master/master_tserver.h"
#include "yb/master/mini_master.h"
#include "yb/master/sys_catalog_constants.h"

#include "yb/server/clock.h"

#include "yb/tablet/tablet.h"
#include "yb/tablet/tablet_metadata.h"
#include "yb/tablet/tablet_peer.h"

#include "yb/tserver/mini_tablet_server.h"
#include "yb/tserver/tablet_server.h"
#include "yb/tserver/ts_tablet_manager.h"

#include "yb/util/sync_point.h"

namespace yb::cdc {

class CDCSDKCdcTableSlotTest : public CDCSDKCdcTableScopeTest {
 public:
  // A slot whose LSNs are commit times, the only kind that a walsender streams from the CDC table
  // and that a table based ack accepts. Sets slot_id_ to it, as CreateSlot does.
  Result<xrepl::StreamId> CreateHybridTimeSlot(
      const std::string& publication_name = "pub", const std::string& slot_name = "test_slot_1") {
    auto repl_conn = VERIFY_RESULT(test_cluster_.ConnectToDBWithReplication(test_namespace_name));
    RETURN_NOT_OK(repl_conn.FetchFormat(
        "CREATE_REPLICATION_SLOT $0 LOGICAL pgoutput (SNAPSHOT 'nothing', yb_publication '$1', "
        "lsn_type 'HYBRID_TIME')",
        slot_name, publication_name));
    slot_id_ = VERIFY_RESULT(xrepl::StreamId::FromString(VERIFY_RESULT(
        repl_conn.FetchRow<std::string>(Format(
            "SELECT yb_stream_id FROM pg_replication_slots WHERE slot_name = '$0'", slot_name)))));
    return slot_id_;
  }

  // What a walsender that streams the slot from the CDC table sends as its client confirms every
  // change that commits before restart_time, and up to confirmed_flush_lsn if given. Goes to the
  // CDC service of the first tserver unless another proxy is given. Sets *restart_lsn, if given,
  // to the restart LSN that the response says the slot has.
  Status AckSlot(
      const xrepl::StreamId& slot_id, HybridTime restart_time,
      std::optional<uint64_t> confirmed_flush_lsn = std::nullopt,
      CDCServiceProxy* proxy = nullptr, uint64_t* restart_lsn = nullptr) {
    return UpdateAndPersistLSN(
        slot_id, confirmed_flush_lsn.value_or(restart_time.ToUint64()), restart_time.ToUint64(),
        kVWALSessionId1, /* table_based= */ true, proxy, restart_lsn);
  }

  // A time from the hybrid clock of the tserver that the test's connections go through, rather
  // than the test's wall clock, which can be behind the cluster's clock that a slot's start comes
  // from. That tserver has the commit time of each statement the test ran, so the time is past
  // them.
  HybridTime ClusterNow() {
    return test_cluster()->mini_tablet_server(test_cluster_.pg_ts_idx_)->server()->clock()->Now();
  }

  // The record_id_commit_time of the slot entry of a slot or of the internal stream.
  Result<HybridTime> RestartTime(const xrepl::StreamId& stream_id) {
    const auto row = VERIFY_RESULT(ReadSlotEntryFromStateTable(stream_id));
    SCHECK(row, NotFound, Format("No slot entry for stream $0", stream_id));
    return row->record_id_commit_time;
  }

  // restart_lsn, confirmed_flush_lsn and record_id_commit_time of the slot entry of a slot or of
  // the internal stream.
  using SlotPosition = std::tuple<uint64_t, uint64_t, HybridTime>;
  Result<SlotPosition> Position(const xrepl::StreamId& stream_id) {
    const auto row = VERIFY_RESULT(ReadSlotEntryFromStateTable(stream_id));
    SCHECK(row, NotFound, Format("No slot entry for stream $0", stream_id));
    return SlotPosition{row->restart_lsn, row->confirmed_flush_lsn, row->record_id_commit_time};
  }

  Status WaitForRestartTime(const xrepl::StreamId& stream_id, HybridTime expected) {
    return LoggedWaitFor(
        [&]() -> Result<bool> { return VERIFY_RESULT(RestartTime(stream_id)) == expected; },
        kTimeout, Format("Wait for the restart time of stream $0 to be $1", stream_id, expected));
  }

  // A poller of the sys catalog tablet has polled past the time, on any tserver.
  Status WaitForSysCatalogPolledPast(HybridTime time) {
    return LoggedWaitFor(
        [&] {
          for (const auto tserver_index : SysCatalogPollingTservers()) {
            const auto safe_time = SysCatalogPollerSafeTime(tserver_index);
            if (safe_time.ok() && *safe_time > time) {
              return true;
            }
          }
          return false;
        },
        kTimeout, Format("Wait for the sys catalog to be polled past $0", time));
  }

  // Waits for the sys catalog row of the internal stream in cdc_state to have a safe time past the
  // time, and returns the checkpoint in it. The poller writes its safe time there along with the
  // checkpoint it retains, so that is the checkpoint it retained once it had polled past the time,
  // and the one the master moves the sys catalog's barriers to.
  Result<OpId> WaitForSysCatalogRowPast(const xrepl::StreamId& internal_stream, HybridTime time) {
    auto cdc_state_table = MakeCDCStateTable(test_client());
    std::optional<OpId> checkpoint;
    RETURN_NOT_OK(LoggedWaitFor(
        [&]() -> Result<bool> {
          const auto row = VERIFY_RESULT(cdc_state_table.TryFetchEntry(
              {master::kSysCatalogTabletId, internal_stream},
              CDCStateTableEntrySelector().IncludeCheckpoint().IncludeCDCSDKSafeTime()));
          if (!row || !row->checkpoint || !row->cdc_sdk_safe_time ||
              HybridTime(*row->cdc_sdk_safe_time) <= time) {
            return false;
          }
          checkpoint = *row->checkpoint;
          return true;
        },
        kTimeout, Format("Wait for the sys catalog row in cdc_state to pass $0", time)));
    return *checkpoint;
  }

  // The op id at which the first transaction to commit on the tablet after op_id applies. A
  // checkpoint before it keeps the transaction's intents, even one past some of its writes.
  Result<OpId> FirstCommitAfter(const tablet::TabletPeerPtr& peer, const OpId& op_id) {
    OpId commit;
    RETURN_NOT_OK(LoggedWaitFor(
        [&]() -> Result<bool> {
          const auto last = VERIFY_RESULT(peer->GetRaftConsensus())->GetLastCommittedOpId();
          if (last.index <= op_id.index) {
            return false;
          }
          consensus::ReplicateMsgs messages;
          int64_t segment = 0;
          RETURN_NOT_OK(VERIFY_RESULT(peer->log()->GetLogReader())->ReadReplicatesInRange(
              op_id.index + 1, last.index, log::LogReader::kNoSizeLimit,
              log::ObeyMemoryLimit::kFalse, &messages, &segment));
          for (const auto& message : messages) {
            if (message->op_type() == consensus::OperationType::UPDATE_TRANSACTION_OP &&
                message->transaction_state().status() == TransactionStatus::APPLYING) {
              commit = OpId::FromPB(message->id());
              return true;
            }
          }
          return false;
        },
        kTimeout, Format("Wait for a transaction to commit after $0", op_id)));
    return commit;
  }

  // Returns once the leader master has run, from start to end after the call, restart_time_passes
  // passes of its catalog manager's CDC bg task, which moves the restart time of the internal
  // stream, and barrier_passes passes of its CDC service's bg task, which moves the sys catalog's
  // retention barriers from cdc_state. A check after it that either has not moved is then not a
  // matter of how long the test waited.
  Status WaitForMasterPasses(int restart_time_passes, int barrier_passes) {
    auto* leader = VERIFY_RESULT(test_cluster()->GetLeaderMiniMaster());
    // The CDC service of every master runs the bg task's sync point. Only the leader runs the
    // catalog manager's.
    const void* leader_cdc_service = leader->master()->tablet_server()->GetCDCService().get();
    std::atomic<int> restart_time_starts{0};
    std::atomic<int> barrier_starts{0};
    SyncPointScope sync_point;
    sync_point->SetCallBack(
        "CdcsdkManager::RefreshCdcTableRegistry::Start", [&](void*) { ++restart_time_starts; });
    sync_point->SetCallBack("CDCMasterBgTask::Start", [&](void* arg) {
      if (arg == leader_cdc_service) {
        ++barrier_starts;
      }
    });
    sync_point->EnableProcessing();
    // A pass has ended once the next one starts. The pass that is running at the call has not
    // started after it, and is not counted.
    const auto done = [](const std::atomic<int>& starts, int passes) {
      return passes == 0 || starts.load() > passes;
    };
    return LoggedWaitFor(
        [&] {
          return done(restart_time_starts, restart_time_passes) &&
                 done(barrier_starts, barrier_passes);
        },
        kTimeout,
        Format(
            "Wait for $0 restart time passes and $1 barrier passes of the master",
            restart_time_passes, barrier_passes));
  }

  Result<TableId> CdcTableId() {
    const auto table = VERIFY_RESULT(LeaderCatalogManager())
        ->GetTableInfoFromNamespaceNameAndTableName(
            YQL_DATABASE_PGSQL, test_namespace_name, master::kPgYbCdcChangesTableName, "public");
    SCHECK(table, NotFound, "No CDC table");
    return table->id();
  }

  // The bound that each replica of each tablet of the CDC table holds, invalid for none.
  Result<std::vector<HybridTime>> ReplicaBounds() {
    const auto table_id = VERIFY_RESULT(CdcTableId());
    std::vector<HybridTime> result;
    for (size_t i = 0; i != test_cluster()->num_tablet_servers(); ++i) {
      auto* server = test_cluster()->mini_tablet_server(i)->server();
      for (const auto& peer : server->tablet_manager()->GetTabletPeersWithTableId(table_id)) {
        auto tablet = peer->shared_tablet_maybe_null();
        result.push_back(tablet ? tablet->metadata()->cdc_table_gc_bound() : HybridTime());
      }
    }
    SCHECK(!result.empty(), IllegalState, "No replica of the CDC table");
    return result;
  }

  Status WaitForReplicaBoundsAtLeast(HybridTime bound) {
    return LoggedWaitFor(
        [&]() -> Result<bool> {
          for (const auto& held : VERIFY_RESULT(ReplicaBounds())) {
            if (!held.is_valid() || held < bound) {
              return false;
            }
          }
          return true;
        },
        kTimeout, Format("Wait for every replica of the CDC table to hold a bound >= $0", bound));
  }

  Status FlushAndCompact() {
    RETURN_NOT_OK(test_cluster()->FlushTablets());
    return test_cluster()->CompactTablets();
  }
};

}  // namespace yb::cdc
