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

// The helpers of the system tests of the CDC table: pg_recvlogical clients that are killed
// and started again, and the checks that every row was streamed exactly once.

#pragma once

#include <cstdlib>
#include <functional>
#include <iterator>
#include <unordered_map>
#include <utility>

#include "yb/integration-tests/cdcsdk_cdc_table_reader_ddl_test_base.h"

namespace yb::cdc {

class CDCSDKCdcTableSystemTest : public CDCSDKCdcTableReaderDdlTest {
 public:
  // How far the CDC safe time that tserver 0 has for the database is behind now.
  Result<MonoDelta> CdcSafeTimeLag(PgOid database_oid) {
    const auto safe_time = VERIFY_RESULT(CdcSafeTime(0, database_oid));
    SCHECK(safe_time.is_valid(), IllegalState, "No CDC safe time");
    return MonoDelta::FromMicroseconds(
        static_cast<int64_t>(Now().GetPhysicalValueMicros()) -
        static_cast<int64_t>(safe_time.GetPhysicalValueMicros()));
  }

  // Inserts a row of a (id, a, b) table, then updates a and then both a and b, and checks the
  // changes of the CDC table, as "op before after", and what the walsender streams.
  void TestUpdatesOfPackedRow(
      const std::string& expected_changes, const std::string& expected_output) {
    ASSERT_OK(SetUpCluster());
    auto conn = ASSERT_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
    ASSERT_OK(conn.Execute("CREATE TABLE t1 (id INT PRIMARY KEY, a INT, b INT)"));
    ASSERT_OK(conn.Execute("ALTER TABLE t1 REPLICA IDENTITY FULL"));
    ASSERT_OK(conn.Execute("CREATE PUBLICATION pub FOR TABLE t1"));
    ASSERT_OK(CreateTextSlot(conn, "slot1"));

    ASSERT_OK(conn.Execute("INSERT INTO t1 VALUES (1, 1, 1)"));
    ASSERT_OK(conn.Execute("UPDATE t1 SET a = 2 WHERE id = 1"));
    ASSERT_OK(conn.Execute("UPDATE t1 SET a = 3, b = 3 WHERE id = 1"));
    const auto t1_filter = ASSERT_RESULT(TableFilter("t1"));
    ASSERT_OK(WaitForChanges(conn, 3, t1_filter));

    const auto changes = ASSERT_RESULT(conn.FetchAllAsString(Format(
        "SELECT op::text || ' ' || COALESCE($1 || ',' || $2, '-') || ' ' || "
        "COALESCE($3 || ',' || $4, '-') FROM $0 WHERE $5 "
        "ORDER BY commit_time, record_time, write_id",
        master::kPgYbCdcChangesTableName, Int32Value("before", 2), Int32Value("before", 3),
        Int32Value("after", 2), Int32Value("after", 3), t1_filter)));
    ASSERT_EQ(changes, expected_changes);

    const auto out_file = GetTestPath("walsender.out");
    auto recvlogical = ASSERT_RESULT(StartRecvlogical("slot1", out_file));
    ASSERT_EQ(ASSERT_RESULT(WaitForOutput(out_file, expected_output)), expected_output);
    ASSERT_OK(StopRecvlogical(*recvlogical));
  }

  // t2 leaves the stream by the statement `leave` while its pollers and the sys catalog's are
  // paused, as in DroppedTableSeenLate, so neither its last change nor that it left is in the CDC
  // table when the master leader changes. The new leader must still have t2 polled until that
  // change is written: the walsender streams it, and then t2 is no longer polled.
  void TestDrainAcrossMasterFailover(const std::string& publication, const std::string& leave) {
    ASSERT_OK(SetUpCluster(3 /* num_masters */));
    auto conn = ASSERT_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
    ASSERT_OK(CreateTestTable(conn, "t1"));
    ASSERT_OK(CreateTestTable(conn, "t2"));
    ASSERT_OK(conn.Execute(publication));
    // A slot bound to a publication polls only its tables, so t2 is drained when it leaves.
    // pg_create_logical_replication_slot gives a slot every table, which nothing drains.
    ASSERT_OK(CreatePublicationSlot("pub", "slot1"));
    const auto t2 = ASSERT_RESULT(GetTestTable("t2"));

    ASSERT_OK(conn.Execute("INSERT INTO t1 VALUES (1, 'a')"));
    ASSERT_OK(WaitForChanges(conn, 1, ASSERT_RESULT(TableFilter("t1"))));
    const auto out_file = GetTestPath("walsender.out");
    auto recvlogical = ASSERT_RESULT(StartPgoutputRecvlogical("slot1", "pub", out_file));
    const std::string kFirst =
        "BEGIN\n"
        "t1 INSERT id=1 v=a\n"
        "COMMIT\n";
    ASSERT_EQ(ASSERT_RESULT(WaitForOutput(out_file, kFirst, DecodePgoutput)), kFirst);

    auto paused = t2.tablet_ids;
    paused.push_back(master::kSysCatalogTabletId);
    PausePollersOf(paused);
    ASSERT_OK(conn.Execute("INSERT INTO t2 VALUES (1, 'x')"));
    ASSERT_OK(conn.Execute(leave));
    ASSERT_OK(conn.Execute("INSERT INTO t1 VALUES (2, 'b')"));
    ASSERT_EQ(ASSERT_RESULT(CountChanges(conn, t2.filter)), 0);
    // The old leader still polls t2, so the new one must take the drain over from it.
    ASSERT_TRUE(ASSERT_RESULT(IsTablePolled(t2.table_id)));

    ASSERT_OK(test_cluster()->StepDownMasterLeaderAndWaitForNewLeader());
    ResumePollers();

    const std::string kAll =
        kFirst +
        "BEGIN\n"
        "t2 INSERT id=1 v=x\n"
        "COMMIT\n"
        "BEGIN\n"
        "t1 INSERT id=2 v=b\n"
        "COMMIT\n";
    ASSERT_EQ(ASSERT_RESULT(WaitForOutput(out_file, kAll, DecodePgoutput)), kAll);
    ASSERT_OK(WaitForPolling(t2, false /* polled */));
    ASSERT_EQ(ASSERT_RESULT(WaitForOutput(out_file, kAll, DecodePgoutput)), kAll);

    ASSERT_OK(StopRecvlogical(*recvlogical));
  }

  // The whole transactions of test_decoding output, or of pgoutput output as DecodePgoutput prints
  // it, in the order streamed, each as the ids of the rows that it inserted into the table. What
  // follows the last COMMIT is left out: a client that is killed can stop in the middle of a
  // transaction, or of a line.
  static std::vector<std::vector<int>> StreamedTransactions(
      const std::string& output, const std::string& table, bool pgoutput = false) {
    std::vector<std::vector<int>> result;
    std::optional<std::vector<int>> current;
    const auto prefix = pgoutput ? Format("$0 INSERT id=", table)
                                 : Format("table public.$0: INSERT: id[integer]:", table);
    std::vector<std::string> lines;
    boost::split(lines, output, boost::is_any_of("\n"));
    // What follows the last newline.
    lines.pop_back();
    for (const auto& line : lines) {
      if (line == "BEGIN") {
        current.emplace();
      } else if (line == "COMMIT") {
        if (current) {
          result.push_back(std::move(*current));
        }
        current.reset();
      } else if (current && line.starts_with(prefix)) {
        current->push_back(std::stoi(line.substr(prefix.size())));
      }
    }
    return result;
  }

  static std::vector<std::vector<int>> SortedTransactions(
      const std::string& output, const std::string& table) {
    auto result = StreamedTransactions(output, table);
    for (auto& txn : result) {
      std::ranges::sort(txn);
    }
    return result;
  }

  static std::vector<int> IdRange(int first, int last) {
    std::vector<int> result(last - first + 1);
    std::iota(result.begin(), result.end(), first);
    return result;
  }

  // One connection of a client to a slot: the file that it wrote, and what the slot had confirmed
  // when it connected.
  struct ClientSession {
    std::string out_file;
    uint64_t confirmed_at_start;
    bool pgoutput = false;
  };

  // pg_recvlogical on a test_decoding slot, or with a publication on a pgoutput slot bound to it,
  // confirming what it gets every second. It does not reconnect on its own, so that the test knows
  // where each connection started from.
  struct Client {
    std::string slot_name;
    std::string publication = {};
    std::unique_ptr<Subprocess> process = nullptr;
    std::vector<ClientSession> sessions = {};
  };

  static Result<std::vector<std::vector<int>>> SessionTransactions(
      const ClientSession& session, const std::string& table) {
    auto output = VERIFY_RESULT(ReadOutput(session.out_file));
    if (session.pgoutput) {
      output = VERIFY_RESULT(DecodePgoutput(output));
    }
    return StreamedTransactions(output, table, session.pgoutput);
  }

  Status StartClient(Client* client) {
    RETURN_NOT_OK(WaitForSlotInactive(client->slot_name));
    uint64_t confirmed = 0;
    RETURN_NOT_OK(LoggedWaitFor(
        [&]() -> Result<bool> {
          auto conn = test_cluster_.ConnectToDB(test_namespace_name);
          if (!conn.ok()) {
            return false;
          }
          auto result = ConfirmedFlush(*conn, client->slot_name);
          if (!result.ok()) {
            return false;
          }
          confirmed = static_cast<uint64_t>(*result);
          return true;
        },
        kTimeout, "Read the slot's confirmed position"));
    const auto out_file =
        GetTestPath(Format("$0_session$1.out", client->slot_name, client->sessions.size() + 1));
    LOG(INFO) << "Client session " << client->sessions.size() + 1 << " of " << client->slot_name
              << " starts after " << confirmed;
    auto args = kAckOften;
    args.push_back("--no-loop");
    const bool pgoutput = !client->publication.empty();
    client->process = VERIFY_RESULT(
        pgoutput ? StartPgoutputRecvlogical(client->slot_name, client->publication, out_file, args)
                 : StartRecvlogical(client->slot_name, out_file, args));
    client->sessions.push_back({out_file, confirmed, pgoutput});
    return Status::OK();
  }

  void KillClient(Client* client, int signal) {
    WARN_NOT_OK(client->process->KillNoCheckIfRunning(signal), "Kill the client");
    int rc = 0;
    WARN_NOT_OK(client->process->Wait(&rc), "Wait for the client");
  }

  // Connects the client again if it has exited, as when its walsender failed.
  Status EnsureClientRunning(Client* client) {
    int rc = 0;
    if (!client->process->WaitNoBlock(&rc).ok()) {
      return Status::OK();
    }
    LOG(INFO) << "The client of " << client->slot_name << " exited with " << rc;
    return StartClient(client);
  }

  // Waits until the client has streamed every row of the table, connecting it again as needed.
  Status WaitForAllStreamed(
      pgwrapper::PGConn& conn, const std::string& table_name, Client* client, MonoDelta timeout) {
    const auto num_rows = VERIFY_RESULT(
        conn.FetchRow<int64_t>(Format("SELECT count(*) FROM $0", table_name)));
    size_t num_streamed = 0;
    auto status = LoggedWaitFor(
        [&]() -> Result<bool> {
          RETURN_NOT_OK(EnsureClientRunning(client));
          num_streamed = VERIFY_RESULT(StreamedIds(*client, table_name)).size();
          return std::cmp_greater_equal(num_streamed, num_rows);
        },
        timeout, Format("Wait for the $0 rows of $1 to be streamed", num_rows, table_name));
    return status.ok()
               ? status
               : status.CloneAndAppend(Format("$0 of $1 streamed", num_streamed, num_rows));
  }

  // Checks what the client's connections streamed of a table made by CreateTestTable, which has
  // only had rows inserted, each once, after the slot was created, against PostgreSQL's contract
  // for a slot:
  // - Every row is streamed.
  // - A connection streams a transaction whole, once, and in commit order. Transactions with the
  //   same commit time are one.
  // - A connection streams no transaction that commits at or before what the slot had confirmed
  //   when it connected. One after that may be streamed again by the next connection.
  // - A connection skips no transaction between the first and the last that it streamed. A gap
  //   that the next connection fills, because the slot never confirmed past it, is still a gap.
  void VerifyExactlyOnce(
      pgwrapper::PGConn& conn, const std::string& table_name,
      const std::vector<ClientSession>& sessions) {
    const auto filter = ASSERT_RESULT(TableFilter(table_name));
    std::unordered_map<int, uint64_t> commit_time_of;
    std::map<uint64_t, std::set<int>> ids_at;
    for (const auto& [id, commit_time] : ASSERT_RESULT((conn.FetchRows<int32_t, int64_t>(Format(
             "SELECT ($0)::int, commit_time FROM $1 WHERE $2 AND op = 'I'",
             Int32Value("after", kIdAttnum), master::kPgYbCdcChangesTableName, filter))))) {
      ASSERT_TRUE(commit_time_of.emplace(id, commit_time).second)
          << "Row " << id << " is in the CDC table twice";
      ids_at[commit_time].insert(id);
    }
    const auto num_rows = ASSERT_RESULT(
        conn.FetchRow<int64_t>(Format("SELECT count(*) FROM $0", table_name)));
    ASSERT_GT(num_rows, 0);
    ASSERT_EQ(commit_time_of.size(), num_rows);

    std::set<int> streamed;
    for (size_t i = 0; i < sessions.size(); ++i) {
      const auto& session = sessions[i];
      uint64_t first_commit_time = 0;
      uint64_t last_commit_time = 0;
      size_t num_txns = 0;
      for (const auto& txn : ASSERT_RESULT(SessionTransactions(session, table_name))) {
        if (txn.empty()) {
          continue;
        }
        const auto it = commit_time_of.find(txn[0]);
        ASSERT_NE(it, commit_time_of.end())
            << "Session " << i + 1 << " streamed row " << txn[0] << ", which was not inserted";
        const auto commit_time = it->second;
        const std::set<int> txn_ids(txn.begin(), txn.end());
        ASSERT_EQ(txn_ids.size(), txn.size())
            << "Session " << i + 1 << " streamed a row twice in the transaction of " << txn[0];
        ASSERT_EQ(txn_ids, ids_at[commit_time])
            << "Session " << i + 1 << " streamed the transaction that committed at "
            << commit_time << " in part, or with rows of another";
        ASSERT_GT(commit_time, last_commit_time)
            << "Session " << i + 1 << " streamed the transaction of " << txn[0]
            << " out of commit order, or twice";
        ASSERT_GT(commit_time, session.confirmed_at_start)
            << "Session " << i + 1 << " streamed the transaction of " << txn[0]
            << ", which the slot had confirmed";
        if (num_txns++ == 0) {
          first_commit_time = commit_time;
        }
        last_commit_time = commit_time;
        streamed.insert(txn.begin(), txn.end());
      }
      // The check starts at the first transaction streamed rather than at confirmed_at_start: an
      // ack of the previous connection may land after confirmed_at_start was read, and move the
      // slot on. Streamed commit times only go up, so as many as the table has in the range means
      // none was skipped.
      if (num_txns > 0) {
        const auto num_in_range = static_cast<size_t>(std::distance(
            ids_at.lower_bound(first_commit_time), ids_at.upper_bound(last_commit_time)));
        ASSERT_EQ(num_txns, num_in_range)
            << "Session " << i + 1 << " skipped a transaction that committed between "
            << first_commit_time << " and " << last_commit_time;
      }
    }
    ASSERT_EQ(streamed.size(), num_rows) << "Rows were not streamed";
    LOG(INFO) << num_rows << " rows streamed by " << sessions.size() << " connections";
  }

  void TestTableCreatedBeforeMasterFailover(bool drop);

  // The lines of the output that contain the text, each with its newline.
  static std::string LinesWith(const std::string& output, const std::string& text) {
    std::vector<std::string> lines;
    boost::split(lines, output, boost::is_any_of("\n"));
    std::string result;
    for (const auto& line : lines) {
      if (line.find(text) != std::string::npos) {
        result += line + "\n";
      }
    }
    return result;
  }

  // Streams t1 through a client of slot1 while rows are inserted into it and disturb runs, then
  // checks that every row was streamed exactly once. disturb connects the client again wherever its
  // walsender can have failed.
  void RunExactlyOnce(
      pgwrapper::PGConn& conn, const std::function<void(Client*)>& disturb,
      MonoDelta timeout = kTimeMultiplier * 120s) {
    Client client{"slot1"};
    ASSERT_OK(StartClient(&client));
    TestThreadHolder insert_threads;
    StartInserts(&insert_threads, "t1");
    ASSERT_NO_FATALS(disturb(&client));
    insert_threads.Stop();

    ASSERT_OK(WaitForAllStreamed(conn, "t1", &client, timeout));
    KillClient(&client, SIGINT);
    ASSERT_NO_FATALS(VerifyExactlyOnce(conn, "t1", client.sessions));
  }

  // The ids that the client's connections have streamed of the table.
  Result<std::set<int>> StreamedIds(const Client& client, const std::string& table_name) {
    std::set<int> result;
    for (const auto& session : client.sessions) {
      for (const auto& txn : VERIFY_RESULT(SessionTransactions(session, table_name))) {
        result.insert(txn.begin(), txn.end());
      }
    }
    return result;
  }

  // Adds an INT column to t1. Retried, since it can fail on a conflict with concurrent inserts. IF
  // NOT EXISTS covers a try that failed after it committed.
  Status AddColumnDuringInserts(pgwrapper::PGConn& conn, const std::string& column) {
    return LoggedWaitFor(
        [&]() -> Result<bool> {
          const auto status =
              conn.ExecuteFormat("ALTER TABLE t1 ADD COLUMN IF NOT EXISTS $0 INT", column);
          WARN_NOT_OK(status, "Adding a column");
          return status.ok();
        },
        kTimeout, Format("Add column $0", column));
  }

  // Streams t1 exactly once through inserts, a DDL, a split and a tserver restart, then a row
  // inserted after the pollers have been idle within the idle backoff. For the tests that run it
  // with a poller flag at its other value.
  void StreamExactlyOnceThroughDdlSplitAndRestart() {
    SetTabletSplitTestFlags();
    // One master: SplitTablet works with one only.
    auto conn = ASSERT_RESULT(SetUpStreamedTable(1 /* num_tablets */));
    const auto database_oid = ASSERT_RESULT(DatabaseOid(conn));
    ASSERT_OK(WaitForCdcSafeTimeOnAllTservers(database_oid));

    std::map<HybridTime, int64_t> changes_up_to;
    TestThreadHolder sampling_thread;
    StartSafeTimeSampling(
        &sampling_thread, database_oid, &changes_up_to, true /* servers_restart */);
    Client client{"slot1"};
    ASSERT_OK(StartClient(&client));
    TestThreadHolder insert_threads;
    StartInserts(&insert_threads, "t1");

    SleepFor(3s * kTimeMultiplier);
    ASSERT_OK(AddColumnDuringInserts(conn, "c"));
    SleepFor(3s * kTimeMultiplier);
    ASSERT_NO_FATALS(SplitTablet("t1", ASSERT_RESULT(TabletIds("t1"))[0], 2));
    ASSERT_OK(WaitForPollersOfCurrentTablets("t1"));
    SleepFor(3s * kTimeMultiplier);
    const auto tserver_index = RestartableTservers()[0];
    StopTserver(tserver_index);
    SleepFor(3s * kTimeMultiplier);
    ASSERT_OK(StartTserver(tserver_index));
    ASSERT_OK(EnsureClientRunning(&client));
    SleepFor(3s * kTimeMultiplier);
    insert_threads.Stop();
    ASSERT_OK(WaitForAllStreamed(conn, "t1", &client, 120s * kTimeMultiplier));

    // After the pollers have been idle, a change comes within the idle backoff.
    SleepFor(5s * kTimeMultiplier);
    const auto idle_end = CoarseMonoClock::now();
    ASSERT_OK(conn.Execute("INSERT INTO t1 (id, v) VALUES (0, 'idle')"));
    ASSERT_OK(LoggedWaitFor(
        [&]() -> Result<bool> { return VERIFY_RESULT(StreamedIds(client, "t1")).contains(0); },
        kTimeout, "Wait for the row inserted after idleness to be streamed"));
    const auto latency = CoarseMonoClock::now() - idle_end;
    // IdleTablesDoNotHoldTheSafeTime bounds the latency; on a loaded host a bound here would fail
    // for each flag value.
    LOG(INFO) << "The row inserted after idleness was streamed after " << MonoDelta(latency);

    KillClient(&client, SIGINT);
    ASSERT_NO_FATALS(VerifyExactlyOnce(conn, "t1", client.sessions));
    sampling_thread.Stop();
    // As VerifyInsertsAndSampledSafeTimes, counting the changes of t1 only: with transactional DDL,
    // ADD COLUMN writes the changes of the catalog tables to the CDC table too.
    const auto num_rows = ASSERT_RESULT(conn.FetchRow<int64_t>("SELECT count(*) FROM t1"));
    const auto t1_filter = ASSERT_RESULT(TableFilter("t1"));
    const auto safe_time = ASSERT_RESULT(WaitForCdcSafeTime(0, database_oid, Now()));
    ASSERT_EQ(
        ASSERT_RESULT(CountChanges(
            conn, Format("$0 AND commit_time <= $1", t1_filter, safe_time.ToUint64()))),
        num_rows);
    ASSERT_EQ(ASSERT_RESULT(CountChanges(conn, t1_filter)), num_rows);
    ASSERT_NO_FATALS(VerifySampledSafeTimes(conn, changes_up_to));
  }
};

}  // namespace yb::cdc
