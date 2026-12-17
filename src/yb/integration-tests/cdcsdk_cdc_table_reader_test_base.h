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

// The helpers of the tests that stream the CDC table through a walsender: slots with an output
// plugin and pg_recvlogical.

#pragma once

#include <set>
#include <string>
#include <vector>

#include <boost/algorithm/string/classification.hpp>
#include <boost/algorithm/string/split.hpp>

#include "yb/util/env.h"
#include "yb/util/faststring.h"
#include "yb/util/subprocess.h"

#include "yb/integration-tests/cdcsdk_cdc_table_slot_test_base.h"

namespace yb::cdc {

class CDCSDKCdcTableReaderTest : public CDCSDKCdcTableSlotTest {
 public:
  // The walsender streams the CDC table only with transactional DDL, table-level locks and
  // transactional DDL replication, whatever the defaults of the build type.
  void SetUp() override {
    CDCSDKCdcTableSlotTest::SetUp();
    ToggleDDLMode(/* use_legacy= */ false);
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_yb_enable_replication_slot_transactional_ddl) = true;
  }

  // pg_recvlogical args that ack every second, so the slot's position follows the stream closely.
  static inline const std::vector<std::string> kAckOften{
      "--fsync-interval=1", "--status-interval=1"};
  static inline const std::vector<std::string> kTestDecodingArgs{
      "--option=include-xids=0", "--option=skip-empty-xacts=1"};

  // Creates a HYBRID_TIME slot with the test_decoding plugin, which prints a change as text.
  Status CreateTextSlot(pgwrapper::PGConn& conn, const std::string& slot_name) {
    RETURN_NOT_OK(conn.FetchFormat(
        "SELECT * FROM pg_create_logical_replication_slot('$0', 'test_decoding', false, false, "
        "false, 'HYBRID_TIME')", slot_name));
    return SetStreamOfSlot(conn);
  }

  // A slot of the test database joins its internal stream, which the tests ask the master about
  // through stream_id_, as after CreateSlot.
  Status SetStreamOfSlot(pgwrapper::PGConn& conn) {
    if (VERIFY_RESULT(conn.FetchRow<std::string>("SELECT current_database()")) ==
        test_namespace_name) {
      stream_id_ = VERIFY_RESULT(InternalStream())->StreamId();
    }
    return Status::OK();
  }

  // Starts pg_recvlogical on the slot. Its walsender reads the CDC table, since the CDC table is
  // on.
  Result<std::unique_ptr<Subprocess>> StartRecvlogical(
      const std::string& slot_name, const std::string& out_file,
      const std::vector<std::string>& extra_args = {}, const std::string& database = "") {
    auto args = kTestDecodingArgs;
    args.insert(args.end(), extra_args.begin(), extra_args.end());
    return StartRecvlogicalWithArgs(slot_name, out_file, args, database);
  }

  // pg_options, if given, is what PGOPTIONS passes to the walsender's backend, such as
  // "-c name=value".
  Result<std::unique_ptr<Subprocess>> StartRecvlogicalWithArgs(
      const std::string& slot_name, const std::string& out_file,
      const std::vector<std::string>& extra_args, const std::string& database = "",
      const std::string& pg_options = "") {
    auto proc = MakeRecvlogical(slot_name, out_file, extra_args, database, pg_options);
    RETURN_NOT_OK(proc->Start());
    return proc;
  }

  std::unique_ptr<Subprocess> MakeRecvlogical(
      const std::string& slot_name, const std::string& out_file,
      const std::vector<std::string>& extra_args, const std::string& database = "",
      const std::string& pg_options = "") {
    const auto& pg = test_cluster_.pg_host_port_;
    const auto pg_recvlogical = GetPgToolPath("pg_recvlogical");
    std::vector<std::string> args{
        pg_recvlogical, Format("--dbname=$0", database.empty() ? test_namespace_name : database),
        "--username=yugabyte",
        Format("--host=$0", pg.host()), Format("--port=$0", pg.port()),
        Format("--slot=$0", slot_name), Format("--file=$0", out_file)};
    args.insert(args.end(), extra_args.begin(), extra_args.end());
    args.push_back("--start");
    auto proc = std::make_unique<Subprocess>(pg_recvlogical, args);
    if (!pg_options.empty()) {
      proc->SetEnv("PGOPTIONS", pg_options);
    }
    return proc;
  }

  // Waits until the output file has at least as much as expected, then returns what it has.
  Result<std::string> WaitForOutput(
      const std::string& out_file, const std::string& expected,
      Result<std::string> (*decode)(const std::string&) = nullptr) {
    std::string content;
    auto status = LoggedWaitFor(
        [&]() -> Result<bool> {
          // The file does not exist until pg_recvlogical has connected.
          if (!Env::Default()->FileExists(out_file)) {
            return false;
          }
          faststring data;
          RETURN_NOT_OK(ReadFileToString(Env::Default(), out_file, &data));
          content = data.ToString();
          if (decode) {
            content = VERIFY_RESULT(decode(content));
          }
          return content.size() >= expected.size();
        },
        kTimeout, "Wait for the walsender output");
    // The caller compares the output with the expectation, which says more than a timeout.
    if (!status.ok() && content.empty()) {
      return status;
    }
    return content;
  }

  // The slot's confirmed flush position, a hybrid time.
  static Result<int64_t> ConfirmedFlush(pgwrapper::PGConn& conn, const std::string& slot_name) {
    return conn.FetchRow<int64_t>(Format(
        "SELECT (confirmed_flush_lsn - '0/0'::pg_lsn)::bigint FROM pg_replication_slots "
        "WHERE slot_name = '$0'",
        slot_name));
  }

  // t1 of CreateTestTable in publication pub, and the test_decoding slot slot1, on a new cluster.
  Result<pgwrapper::PGConn> SetUpStreamedTable(int num_tablets = 3) {
    RETURN_NOT_OK(SetUpCluster());
    auto conn = VERIFY_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
    RETURN_NOT_OK(CreateTestTable(conn, "t1", num_tablets));
    RETURN_NOT_OK(conn.Execute("CREATE PUBLICATION pub FOR TABLE t1"));
    RETURN_NOT_OK(CreateTextSlot(conn, "slot1"));
    return conn;
  }

  static Status StopRecvlogical(Subprocess& recvlogical) {
    RETURN_NOT_OK(recvlogical.Kill(SIGINT));
    return recvlogical.Wait();
  }

  // Waits a while, then checks that the output is still the expected one.
  static void ExpectNoMoreOutput(
      const std::string& out_file, const std::string& expected,
      Result<std::string> (*decode)(const std::string&) = nullptr) {
    SleepFor(3s * kTimeMultiplier);
    auto output = ASSERT_RESULT(ReadOutput(out_file));
    if (decode) {
      output = ASSERT_RESULT(decode(output));
    }
    ASSERT_EQ(output, expected);
  }

  // The commit time of the insert of the row of a table made by CreateTestTable. Signed, as
  // ConfirmedFlush is, to compare with it.
  Result<int64_t> CommitTimeOfInsert(
      pgwrapper::PGConn& conn, const std::string& table_filter, int id) {
    return conn.FetchRow<int64_t>(Format(
        "SELECT commit_time FROM $0 WHERE $1 AND op = 'I' AND ($2)::int = $3",
        master::kPgYbCdcChangesTableName, table_filter, Int32Value("after", kIdAttnum), id));
  }

  // Waits until no walsender has the slot. One whose client was killed lets go of it once it
  // notices.
  Status WaitForSlotInactive(const std::string& slot_name) {
    return LoggedWaitFor(
        [&]() -> Result<bool> {
          // Servers may restart in the meantime.
          auto conn = test_cluster_.ConnectToDB(test_namespace_name);
          if (!conn.ok()) {
            return false;
          }
          auto active = conn->FetchRow<bool>(Format(
              "SELECT active FROM pg_replication_slots WHERE slot_name = '$0'", slot_name));
          return active.ok() && !*active;
        },
        kTimeout, Format("Wait for slot $0 to be inactive", slot_name));
  }

  // Runs pg_recvlogical on the slot, whose walsender is expected to fail, and returns what the
  // client printed to stderr once it has exited. An error, with what it streamed, if it still
  // streams after a while.
  Result<std::string> RecvlogicalError(
      const std::string& slot_name, const std::vector<std::string>& extra_args = {},
      const std::string& pg_options = "") {
    const auto out_file = GetTestPath(Format("$0_expected_error.out", slot_name));
    std::vector<std::string> args{"--no-loop"};
    args.insert(args.end(), extra_args.begin(), extra_args.end());
    auto proc = MakeRecvlogical(slot_name, out_file, args, "" /* database */, pg_options);
    proc->PipeParentStderr();
    RETURN_NOT_OK(proc->Start());
    // Taken while the client runs: Subprocess offers its pipes only then.
    const int stderr_fd = proc->ReleaseChildStderrFd();
    auto close_stderr = ScopeExit([stderr_fd] { close(stderr_fd); });
    int rc = 0;
    const auto status = LoggedWaitFor(
        [&] { return proc->WaitNoBlock(&rc).ok(); }, 30s * kTimeMultiplier,
        Format("Wait for the client of $0 to fail", slot_name));
    if (!status.ok()) {
      WARN_NOT_OK(proc->KillNoCheckIfRunning(SIGKILL), "Kill the client");
      WARN_NOT_OK(proc->Wait(&rc), "Wait for the client");
      return status.CloneAndAppend(Format("It streamed: $0", VERIFY_RESULT(ReadOutput(out_file))));
    }
    std::string error;
    char buf[4096];
    for (;;) {
      const auto n = read(stderr_fd, buf, sizeof(buf));
      if (n <= 0) {
        break;
      }
      error.append(buf, n);
    }
    LOG(INFO) << "The client of " << slot_name << " exited with " << rc << ": " << error;
    SCHECK_NE(rc, 0, IllegalState, Format("The client exited with 0: $0", error));
    return error;
  }

  // The number of whole transactions in test_decoding output. What follows the last newline is
  // left out: a client that is killed can stop in the middle of a line.
  static size_t CountTransactions(const std::string& output) {
    std::vector<std::string> lines;
    boost::split(lines, output, boost::is_any_of("\n"));
    lines.pop_back();
    return std::ranges::count(lines, "COMMIT");
  }

  // Waits until the output has at least num_transactions whole transactions, and returns it.
  Result<std::string> WaitForTransactions(
      const std::string& out_file, size_t num_transactions, MonoDelta timeout = kTimeout) {
    std::string output;
    RETURN_NOT_OK(LoggedWaitFor(
        [&]() -> Result<bool> {
          output = VERIFY_RESULT(ReadOutput(out_file));
          return CountTransactions(output) >= num_transactions;
        },
        timeout, Format("Wait for $0 transactions in $1", num_transactions, out_file)));
    return output;
  }

  // What pg_recvlogical has written to the file so far: nothing before it has connected.
  static Result<std::string> ReadOutput(const std::string& out_file) {
    if (!Env::Default()->FileExists(out_file)) {
      return std::string();
    }
    faststring data;
    RETURN_NOT_OK(ReadFileToString(Env::Default(), out_file, &data));
    return data.ToString();
  }

  // The streams that the CDC table pollers of all tservers poll.
  std::set<xrepl::StreamId> PolledStreams() {
    std::set<xrepl::StreamId> streams;
    for (size_t i = 0; i < test_cluster()->num_tablet_servers(); ++i) {
      auto* consumer = test_cluster()->mini_tablet_server(i)->server()->GetXClusterConsumer();
      if (!consumer) {
        continue;
      }
      for (const auto& poller : consumer->TEST_ListPollers()) {
        streams.insert(poller->GetProducerTabletInfo().stream_id);
      }
    }
    return streams;
  }

  // The ids of the rows that test_decoding output inserts into the table, in order.
  static std::vector<int> InsertedIds(const std::string& output, const std::string& table) {
    std::vector<int> ids;
    const auto prefix = Format("table public.$0: INSERT: id[integer]:", table);
    std::vector<std::string> lines;
    boost::split(lines, output, boost::is_any_of("\n"));
    for (const auto& line : lines) {
      if (line.starts_with(prefix)) {
        ids.push_back(std::stoi(line.substr(prefix.size())));
      }
    }
    return ids;
  }
};

}  // namespace yb::cdc
