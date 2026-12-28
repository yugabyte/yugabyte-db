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

// The helpers of the tests of the reader across DDL.

#pragma once

#include <csignal>

#include "yb/integration-tests/cdcsdk_cdc_table_reader_publication_test_base.h"
#include "yb/integration-tests/mini_cluster.h"
#include "yb/master/master.h"
#include "yb/master/master_tserver.h"
#include "yb/master/mini_master.h"
#include "yb/util/sync_point.h"

namespace yb::cdc {

// PgoutputDecoder, with a line for a RELATION message too, such as "t1 RELATION id:23 v:25" with
// the type OID of each column, and "t1 RELATION(new relid) ..." if the relation of that name had
// another OID before. The name has the schema unless that is public.
class PgoutputRelationDecoder : public PgoutputDecoder {
 public:
  using PgoutputDecoder::PgoutputDecoder;

 protected:
  std::string RelationLine(uint32_t relid, const RelationInfo& relation) override {
    std::string line =
        (relation.schema == "public" ? "" : relation.schema + ".") + relation.name + " RELATION";
    const auto [it, inserted] = relids_.emplace(relation.name, relid);
    if (!inserted && it->second != relid) {
      line += "(new relid)";
      it->second = relid;
    }
    for (size_t i = 0; i < relation.columns.size(); ++i) {
      line += Format(" $0:$1", relation.columns[i], relation.type_oids[i]);
    }
    return line;
  }

 private:
  std::unordered_map<std::string, uint32_t> relids_;
};

class CDCSDKCdcTableReaderDdlTest : public CDCSDKCdcTableReaderPublicationTest {
 public:
  // The stream id of a replication slot, which its walsender acks with.
  Result<xrepl::StreamId> SlotStreamId(pgwrapper::PGConn& conn, const std::string& slot_name) {
    return xrepl::StreamId::FromString(VERIFY_RESULT(conn.FetchRow<std::string>(Format(
        "SELECT yb_stream_id FROM pg_replication_slots WHERE slot_name = '$0'", slot_name))));
  }

  // The restart time of the stream's slot entry in cdc_state.
  Result<HybridTime> SlotRestartTime(const xrepl::StreamId& stream_id) {
    const auto entry = VERIFY_RESULT(ReadSlotEntryFromStateTable(stream_id));
    SCHECK(entry, NotFound, "No slot entry for stream $0", stream_id);
    return entry->record_id_commit_time;
  }

  // Streams slot1 while each statement runs in its own transaction. The statements from the DDL on
  // run only once the walsender has decoded those before it, so the walsender has pinned the
  // catalog from before the DDL. Returns the output once it has as much as expected.
  Result<std::string> StreamAcrossDdl(
      pgwrapper::PGConn& conn, const std::vector<std::string>& before_ddl,
      const std::string& expected_before, const std::vector<std::string>& from_ddl,
      const std::string& expected, bool pgoutput = false) {
    const auto out_file = GetTestPath("walsender.out");
    auto recvlogical = VERIFY_RESULT(
        pgoutput ? StartPgoutputRecvlogical("slot1", "pub", out_file)
                 : StartRecvlogical("slot1", out_file));
    Result<std::string> (*decode)(const std::string&) = pgoutput ? &DecodePgoutput : nullptr;
    for (const auto& statement : before_ddl) {
      RETURN_NOT_OK(conn.Execute(statement));
    }
    auto output = VERIFY_RESULT(WaitForOutput(out_file, expected_before, decode));
    if (output == expected_before) {
      for (const auto& statement : from_ddl) {
        RETURN_NOT_OK(conn.Execute(statement));
      }
      output = VERIFY_RESULT(WaitForOutput(out_file, expected, decode));
    }
    RETURN_NOT_OK(recvlogical->Kill(SIGINT));
    RETURN_NOT_OK(recvlogical->Wait());
    return output;
  }

  // A HYBRID_TIME pgoutput slot bound to the publication, so that it polls only the publication's
  // tables. CreateSlot binds a slot the same way, but with the default LSN type, which the
  // walsender can't stream from the CDC table.
  Status CreatePublicationSlot(
      const std::string& publication, const std::string& slot_name,
      const std::string& plugin = "pgoutput") {
    auto conn = VERIFY_RESULT(test_cluster_.ConnectToDBWithReplication(test_namespace_name));
    RETURN_NOT_OK(conn.FetchFormat(
        "CREATE_REPLICATION_SLOT $0 LOGICAL $2 (SNAPSHOT 'nothing', lsn_type 'HYBRID_TIME', "
        "yb_publication '$1')", slot_name, publication, plugin));
    stream_id_ = VERIFY_RESULT(InternalStream())->StreamId();
    return Status::OK();
  }

  static Result<std::string> DecodePgoutputWithRelations(const std::string& data) {
    return PgoutputRelationDecoder(data).Decode();
  }

  // t2 leaves the stream by the statement `leave` in a transaction that is rolled back, so it
  // stays published: its later change is streamed, and it stays polled.
  void TestRolledBackLeave(const std::string& publication, const std::string& leave) {
    ASSERT_OK(SetUpCluster());
    auto conn = ASSERT_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
    ASSERT_OK(CreateTestTable(conn, "t1"));
    ASSERT_OK(CreateTestTable(conn, "t2"));
    ASSERT_OK(conn.Execute(publication));
    // A slot bound to a publication polls only its tables, so t2 would be drained if it left.
    ASSERT_OK(CreatePublicationSlot("pub", "slot1"));
    const auto t2 = ASSERT_RESULT(GetTestTable("t2"));

    ASSERT_OK(conn.Execute("BEGIN"));
    ASSERT_OK(conn.Execute("INSERT INTO t2 VALUES (1, 'x')"));
    ASSERT_OK(conn.Execute(leave));
    ASSERT_OK(conn.Execute("ROLLBACK"));
    ASSERT_OK(conn.Execute("INSERT INTO t2 VALUES (2, 'y')"));
    ASSERT_OK(conn.Execute("INSERT INTO t1 VALUES (1, 'a')"));
    ASSERT_OK(WaitForChanges(conn, 1, t2.filter));
    ASSERT_OK(WaitForChanges(conn, 1, ASSERT_RESULT(TableFilter("t1"))));

    const auto out_file = GetTestPath("walsender.out");
    auto recvlogical = ASSERT_RESULT(StartPgoutputRecvlogical("slot1", "pub", out_file));
    const std::string kExpected =
        "BEGIN\n"
        "t2 INSERT id=2 v=y\n"
        "COMMIT\n"
        "BEGIN\n"
        "t1 INSERT id=1 v=a\n"
        "COMMIT\n";
    ASSERT_EQ(ASSERT_RESULT(WaitForOutput(out_file, kExpected, DecodePgoutput)), kExpected);
    ASSERT_TRUE(ASSERT_RESULT(IsTablePolled(t2.table_id)));

    ASSERT_OK(StopRecvlogical(*recvlogical));
  }

  // Streams slot1 with test_decoding, or with pgoutput on publication pub and the RELATION
  // messages shown. The output must be the expected one, and stay so.
  void VerifyStreamed(
      bool pgoutput, const std::string& expected, const std::string& file_name = "walsender.out") {
    const auto out_file = GetTestPath(file_name);
    auto recvlogical = ASSERT_RESULT(
        pgoutput ? StartPgoutputRecvlogical("slot1", "pub", out_file)
                 : StartRecvlogical("slot1", out_file));
    Result<std::string> (*decode)(const std::string&) =
        pgoutput ? &DecodePgoutputWithRelations : nullptr;
    ASSERT_EQ(ASSERT_RESULT(WaitForOutput(out_file, expected, decode)), expected);
    ASSERT_NO_FATALS(ExpectNoMoreOutput(out_file, expected, decode));
    ASSERT_OK(StopRecvlogical(*recvlogical));
  }

  // Returns once the master has set the sys catalog's retention barriers from a cdc_state row that
  // the sys catalog poller wrote after it had polled everything written to the sys catalog before
  // the call. A barrier that is still behind then is held, not late. Sets
  // cdc_state_checkpoint_update_interval_ms to 0 for the rest of the test, so that each poll
  // writes the poller's checkpoint to cdc_state.
  void WaitForSysCatalogBarrierUpdate() {
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_cdc_state_checkpoint_update_interval_ms) = 0;
    // The poll whose response passes the target has sent a checkpoint from before it; the next poll
    // sends one past it.
    for (int i = 0; i < 2; ++i) {
      const auto target = Now();
      ASSERT_OK(LoggedWaitFor(
          [&]() -> Result<bool> {
            for (const auto index : SysCatalogPollingTservers()) {
              const auto safe_time = SysCatalogPollerSafeTime(index);
              if (safe_time.ok() && *safe_time >= target) {
                return true;
              }
            }
            return false;
          },
          kTimeout, "Wait for the sys catalog poller to poll past now"));
    }
    // The master's CDC service sets the sys catalog's barriers in CDCMasterBgTask. A pass
    // that starts after this point reads the cdc_state row above, and it has ended once the next
    // one starts.
    const void* master_cdc_service =
        test_cluster()->mini_master()->master()->tablet_server()->GetCDCService().get();
    std::atomic<int> master_starts{0};
    SyncPointScope sync_point;
    sync_point->SetCallBack("CDCMasterBgTask::Start", [&](void* arg) {
      if (arg == master_cdc_service) {
        ++master_starts;
      }
    });
    sync_point->EnableProcessing();
    ASSERT_OK(LoggedWaitFor(
        [&] { return master_starts.load() >= 2; }, kTimeout,
        "Wait for a pass of the master's CDC bg task that read cdc_state"));
  }
};

// For what only happens when a DDL statement is part of the transaction that it is in.
class CDCSDKCdcTableTransactionalDdlTest : public CDCSDKCdcTableReaderDdlTest {};

// With transactional DDL, a transaction that mixes DDL and DML: each change comes out decoded with
// the catalog as of that change, as PostgreSQL decodes it. Run with test_decoding, and with
// pgoutput, which must send a relation again once its schema has changed, also in the middle of a
// transaction, before its next change.
class CDCSDKCdcTableDdlInTransactionTest : public CDCSDKCdcTableTransactionalDdlTest,
                                           public testing::WithParamInterface<bool> {
 public:
  bool pgoutput() const { return GetParam(); }

  Status CreateSlotOfPlugin(pgwrapper::PGConn& conn) {
    return pgoutput() ? CreatePgoutputSlot(conn, "slot1") : CreateTextSlot(conn, "slot1");
  }

  std::string Expected(const std::string& test_decoding, const std::string& pgoutput) const {
    return this->pgoutput() ? pgoutput : test_decoding;
  }
};

}  // namespace yb::cdc
