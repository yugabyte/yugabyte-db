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

#include <regex>

#include "yb/cdc/cdc_state_table.h"
#include "yb/cdc/cdc_types.h"
#include "yb/client/client.h"
#include "yb/common/constants.h"
#include "yb/common/entity_ids.h"
#include "yb/common/hybrid_time.h"
#include "yb/gutil/endian.h"
#include "yb/integration-tests/cdc_test_util.h"
#include "yb/integration-tests/upgrade-tests/upgrade_test_base.h"
#include "yb/util/backoff_waiter.h"
#include "yb/util/string_util.h"
#include "yb/util/strongly_typed_bool.h"
#include "yb/util/subprocess.h"
#include "yb/util/test_thread_holder.h"
#include "yb/util/test_util.h"
#include "yb/yql/pgwrapper/libpq_utils.h"
#include "yb/yql/pgwrapper/logical_replication_test_utils.h"

namespace yb {

YB_STRONGLY_TYPED_BOOL(IgnoreReadTime);
YB_STRONGLY_TYPED_BOOL(WithNewCol);
// The tables a slot streams: those of a FOR ALL TABLES publication, those of a publication of a
// table list, or, for an output plugin that takes no publication such as wal2json, every table.
enum class SlotTables { kPubForAllTables, kPubForTableList, kNoPublication };

// In 2024.x without ysql_enable_pg_export_snapshot flag:
//   - Must use USE_SNAPSHOT (not EXPORT_SNAPSHOT)
//   - Returns a hybrid time as the snapshot name
//
// In 2024.x with ysql_enable_pg_export_snapshot=true, or in latest version:
//   - Can use EXPORT_SNAPSHOT
//   - Returns a snapshot ID in format: "<32-char-hex>-<32-char-hex>"
class CdcUpgradeTest : public UpgradeTestBase {
 public:
  explicit CdcUpgradeTest(const std::string& from_version = kBuild_2024_2_4_0)
      : UpgradeTestBase(from_version) {}

  void TearDown() override {
    // Old version tservers hang on SIGTERM for 60s if masters are already down (the CDC
    // update_peers_and_metrics thread keeps retrying master lookups), so stop tservers first.
    if (cluster_ && !HasFatalFailure()) {
      cluster_->Shutdown(ExternalMiniCluster::TS_ONLY);
    }
    UpgradeTestBase::TearDown();
  }

 protected:
  static constexpr auto kTableName = "test_table";
  static constexpr auto kDbName = "yugabyte";
  static constexpr auto kPubName = "test_pub";
  // The catalog upgrade restores tables, and then a publication's tables, in name order.
  static constexpr auto kEarlyTable = "a_early";
  static constexpr auto kLateTable = "z_late";

  // A snapshot ID is in the format: two 32-character hex strings separated by a dash.
  // Example: "xxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxx-xxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxx"
  static bool IsSnapshotIdFormat(const std::string& snapshot_name) {
    static const std::regex snapshot_id_pattern(R"(^[a-f0-9]{32}-[a-f0-9]{32}$)");
    return std::regex_match(snapshot_name, snapshot_id_pattern);
  }

  // A hybrid time snapshot name is just a numeric string (decimal digits only).
  // Example: "7319277973024817152"
  static bool IsHybridTimeFormat(const std::string& snapshot_name) {
    if (snapshot_name.empty()) {
      return false;
    }
    return std::all_of(snapshot_name.begin(), snapshot_name.end(), ::isdigit);
  }

  Status PrepareTableWithData() {
    auto conn = VERIFY_RESULT(cluster_->ConnectToDB(kDbName));
    RETURN_NOT_OK(conn.ExecuteFormat(
        "CREATE TABLE $0 (id INT PRIMARY KEY, value TEXT)", kTableName));
    RETURN_NOT_OK(conn.ExecuteFormat(
        "INSERT INTO $0 SELECT i, 'value_' || i FROM generate_series(1, 10) i", kTableName));
    return Status::OK();
  }

  Result<std::string> CreateReplicationSlotWithUseSnapshot(
      const std::string& slot_name, const std::string& plugin = "pgoutput") {
    std::string snapshot_name_value;
    {
      auto repl_conn = VERIFY_RESULT(ConnectToDBWithReplication(kDbName));
      auto result = VERIFY_RESULT(repl_conn.FetchFormat(
          "CREATE_REPLICATION_SLOT $0 LOGICAL $1 USE_SNAPSHOT", slot_name, plugin));
      auto snapshot_name =
          VERIFY_RESULT(pgwrapper::GetValue<std::optional<std::string>>(result.get(), 0, 2));
      SCHECK(snapshot_name.has_value(), IllegalState, "Snapshot name is NULL");
      snapshot_name_value = *snapshot_name;
      LOG(INFO) << "Slot (USE_SNAPSHOT): " << slot_name
                << ", Snapshot Name: " << snapshot_name_value;
    }
    return snapshot_name_value;
  }

  Result<std::string> CreateReplicationSlotWithExportSnapshot(
      const std::string& slot_name, bool explicitly_add_export_snapshot = true) {
    std::string snapshot_name_value;
    {
      auto repl_conn = VERIFY_RESULT(ConnectToDBWithReplication(kDbName));
      auto query = explicitly_add_export_snapshot
          ? Format("CREATE_REPLICATION_SLOT $0 LOGICAL pgoutput EXPORT_SNAPSHOT", slot_name)
          : Format("CREATE_REPLICATION_SLOT $0 LOGICAL pgoutput", slot_name);
      auto result = VERIFY_RESULT(repl_conn.Fetch(query));
      auto snapshot_name =
          VERIFY_RESULT(pgwrapper::GetValue<std::optional<std::string>>(result.get(), 0, 2));
      SCHECK(snapshot_name.has_value(), IllegalState, "Snapshot name is NULL");
      snapshot_name_value = *snapshot_name;
      LOG(INFO) << "Slot: " << slot_name << ", Snapshot Name: " << snapshot_name_value;
    }
    return snapshot_name_value;
  }

  // Returns the slot's stream id and whether it detects publication changes implicitly.
  Result<std::pair<xrepl::StreamId, bool>> GetSlotStream(const std::string& slot_name) {
    auto conn = VERIFY_RESULT(cluster_->ConnectToDB(kDbName));
    auto stream_id = VERIFY_RESULT(xrepl::StreamId::FromString(VERIFY_RESULT(
        conn.FetchRow<std::string>(Format(
            "SELECT yb_stream_id FROM pg_replication_slots WHERE slot_name = '$0'",
            slot_name)))));
    auto client = VERIFY_RESULT(cluster_->CreateClient());
    NamespaceId ns_id;
    TableIds table_ids;
    std::unordered_map<std::string, std::string> options;
    cdc::StreamModeTransactional transactional(false);
    std::optional<bool> implicit;
    RETURN_NOT_OK(client->GetCDCStream(
        stream_id, &ns_id, &table_ids, &options, &transactional, nullptr, nullptr, nullptr,
        nullptr, nullptr, nullptr, nullptr, nullptr, &implicit));
    return std::make_pair(stream_id, implicit.value_or(false));
  }

  Result<std::pair<HybridTime, HybridTime>> GetBarrierAndRestartTime(const std::string& slot_name) {
    const auto stream_id = VERIFY_RESULT(GetSlotStream(slot_name)).first;
    auto client = VERIFY_RESULT(cluster_->CreateClient());
    NamespaceId ns_id;
    TableIds table_ids;
    std::unordered_map<std::string, std::string> options;
    cdc::StreamModeTransactional transactional(false);
    std::optional<HybridTime> barrier_ht;
    RETURN_NOT_OK(client->GetCDCStream(
        stream_id, &ns_id, &table_ids, &options, &transactional, nullptr, nullptr, nullptr,
        nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr,
        nullptr, &barrier_ht));
    SCHECK_FORMAT(barrier_ht, NotFound, "Replication slot $0 has no catalog barrier", slot_name);
    auto conn = VERIFY_RESULT(cluster_->ConnectToDB(kDbName));
    const auto restart_ht = VERIFY_RESULT(conn.FetchRow<int64_t>(Format(
        "SELECT yb_restart_commit_ht FROM pg_replication_slots WHERE slot_name = '$0'",
        slot_name)));
    return std::make_pair(*barrier_ht, HybridTime(restart_ht));
  }

  Result<bool> HasTxnDdlCatalogTables(const std::string& slot_name) {
    const auto stream_id = VERIFY_RESULT(GetSlotStream(slot_name)).first;
    auto conn = VERIFY_RESULT(cluster_->ConnectToDB(kDbName));
    auto db_oid = VERIFY_RESULT(conn.FetchRow<pgwrapper::PGOid>(
        "SELECT oid FROM pg_database WHERE datname = current_database()"));
    auto client = VERIFY_RESULT(cluster_->CreateClient());
    NamespaceId ns_id;
    TableIds table_ids;
    std::unordered_map<std::string, std::string> options;
    cdc::StreamModeTransactional transactional(false);
    RETURN_NOT_OK(client->GetCDCStream(stream_id, &ns_id, &table_ids, &options, &transactional));
    for (auto table_oid : kTxnDdlCatalogTableOids) {
      if (std::ranges::find(table_ids, GetPgsqlTableId(db_oid, table_oid)) == table_ids.end()) {
        return false;
      }
    }
    return true;
  }

  // Returns yb-admin's output, or its error output as the error.
  Result<std::string> RunYbAdmin(const std::string& yb_admin_command, const std::string& arg) {
    auto command = ToStringVector(
        GetToolPath("yb-admin"), "--master_addresses", cluster_->GetMasterAddresses(),
        "--timeout_ms", 60000, yb_admin_command);
    if (!arg.empty()) {
      command.push_back(arg);
    }
    std::string output, error;
    auto status = Subprocess::Call(command, &output, &error);
    LOG(INFO) << "yb-admin output: " << output << ", error output: " << error;
    if (!status.ok()) {
      return STATUS_FORMAT(RuntimeError, "$0: $1", status, error);
    }
    return output;
  }

  Status PrepareSlotForTxnDdl(const std::string& slot_name) {
    auto output =
        VERIFY_RESULT(RunYbAdmin("prepare_replication_slots_for_transactional_ddl", slot_name));
    SCHECK_STR_CONTAINS(
        output, Format("Prepared replication slots for transactional DDL: [$0]", slot_name));
    SCHECK(VERIFY_RESULT(HasTxnDdlCatalogTables(slot_name)), IllegalState,
           Format("$0 lacks the transactional DDL catalog tables", slot_name));
    return Status::OK();
  }

  // Takes effect when the daemons restart in the current version.
  void EnableTxnDdlInCurrentVersion() {
    for (auto* daemon : cluster_->daemons()) {
      for (const auto& flag :
           {"ysql_yb_ddl_transaction_block_enabled", "enable_object_locking_for_table_locks",
            "ysql_enable_concurrent_ddl"}) {
        daemon->AddExtraFlag(flag, "true");
      }
    }
  }

  // Creates pub-refresh slots in the old version, streams from the first, and upgrades without
  // finalizing.
  void CreatePubRefreshSlotsAndUpgrade(const std::vector<std::string>& slot_names) {
    constexpr auto kImplicitFlag = "ysql_yb_enable_implicit_dynamic_tables_logical_replication";
    ExternalMiniClusterOptions opts;
    opts.num_masters = 3;
    opts.num_tablet_servers = 3;
    for (auto* flags : {&opts.extra_master_flags, &opts.extra_tserver_flags}) {
      flags->push_back(Format("--$0=false", kImplicitFlag));
    }
    ASSERT_OK(StartClusterInOldVersion(opts));
    ASSERT_OK(PrepareTableWithData());
    ASSERT_OK(CreatePublicationAndSlots(slot_names));
    for (const auto& slot_name : slot_names) {
      ASSERT_FALSE(ASSERT_RESULT(GetSlotStream(slot_name)).second);
    }
    ASSERT_OK(InsertRows(11, 20));
    ASSERT_OK(CheckNoRowsLost(
        ASSERT_RESULT(StreamRows(slot_names.front(), 20, IgnoreReadTime::kFalse)),
        ExpectedRows(11, 20, WithNewCol::kFalse)));

    for (auto* daemon : cluster_->daemons()) {
      daemon->RemoveExtraFlag(kImplicitFlag);
    }
    EnableTxnDdlInCurrentVersion();
    ASSERT_OK(UpgradeClusterToCurrentVersion(kNoDelayBetweenNodes, /*auto_finalize=*/false));
  }

  void TestImplicitSlotDecodesTxnDdlAfterUpgrade();
  void TestPausedPubRefreshSlotConvertedToImplicit();
  void TestPubRefreshInsideCatalogRestore(SlotTables slot_tables);

  // Each row's value names its table, so streamed rows can be told apart.
  static Status InsertTaggedRows(
      pgwrapper::PGConn& conn, const std::string& table, int first, int last) {
    return conn.ExecuteFormat(
        "INSERT INTO $0 SELECT i, '$0_' || i FROM generate_series($1, $2) i", table, first, last);
  }

  // Returns the first time in (after, before] as of which query returns a nonzero count. query must
  // return 0 as of after, and nonzero as of before and every later time.
  Result<HybridTime> FindFirstTimeCounted(
      const std::string& query, HybridTime after, HybridTime before) {
    auto counted_at = [this, &query](uint64_t read_time) -> Result<bool> {
      // A session that read the catalog as of a time before the upgrade fails to read it again,
      // even as of now, so each read time gets its own connection.
      auto conn = VERIFY_RESULT(cluster_->ConnectToDB(kDbName));
      RETURN_NOT_OK(conn.ExecuteFormat("SET yb_read_time TO '$0 ht'", read_time));
      auto count = conn.FetchRow<int64_t>(query);
      // Reads fail as of times before the catalog upgrade restored the database's catalog version.
      return count.ok() && *count > 0;
    };
    auto lo = after.ToUint64();
    auto hi = before.ToUint64();
    SCHECK(!VERIFY_RESULT(counted_at(lo)), IllegalState, Format("$0 counted as of $1", query, lo));
    SCHECK(VERIFY_RESULT(counted_at(hi)), IllegalState, Format("$0 not counted as of $1", query, hi));
    while (hi - lo > 1) {
      const auto mid = lo + (hi - lo) / 2;
      if (VERIFY_RESULT(counted_at(mid))) {
        hi = mid;
      } else {
        lo = mid;
      }
    }
    return HybridTime(hi);
  }

  Result<uint64_t> GetLastDecidedPubRefreshTime(const std::string& slot_name) {
    const auto stream_id = VERIFY_RESULT(GetSlotStream(slot_name)).first;
    auto client = VERIFY_RESULT(cluster_->CreateClient());
    auto cdc_state_table = cdc::MakeCDCStateTable(client.get());
    auto entry = VERIFY_RESULT(cdc_state_table.TryFetchEntry(
        {kCDCSDKSlotEntryTabletId, stream_id}, cdc::CDCStateTableEntrySelector().IncludeData()));
    SCHECK(
        entry && entry->last_decided_pub_refresh_time, NotFound,
        Format("Slot $0 has no last_decided_pub_refresh_time", slot_name));
    // The time, then T or F for whether the refresh is applied.
    const auto& value = *entry->last_decided_pub_refresh_time;
    return std::stoull(value.substr(0, value.size() - 1));
  }

  // 2026.1 allows USE_SNAPSHOT only inside a transaction.
  Status CreatePublicationAndSlots(const std::vector<std::string>& slot_names) {
    auto conn = VERIFY_RESULT(cluster_->ConnectToDB(kDbName));
    // pgoutput doesn't support YB's default replica identity, CHANGE.
    RETURN_NOT_OK(conn.ExecuteFormat("ALTER TABLE $0 REPLICA IDENTITY DEFAULT", kTableName));
    RETURN_NOT_OK(conn.ExecuteFormat("CREATE PUBLICATION $0 FOR ALL TABLES", kPubName));
    for (const auto& slot : slot_names) {
      RETURN_NOT_OK(CreateReplicationSlotWithExportSnapshot(slot));
    }
    return Status::OK();
  }

  Status InsertRows(int first, int last) {
    auto conn = VERIFY_RESULT(cluster_->ConnectToDB(kDbName));
    return conn.ExecuteFormat(
        "INSERT INTO $0 SELECT i, 'value_' || i FROM generate_series($1, $2) i", kTableName, first,
        last);
  }

  static std::vector<std::string> ExpectedRows(int first, int last, WithNewCol with_new_col) {
    std::vector<std::string> rows;
    for (int i = first; i <= last; ++i) {
      rows.push_back(with_new_col ? Format("$0,value_$0,$0", i) : Format("$0,value_$0", i));
    }
    return rows;
  }

  // Delivery is at least once, so rows before the expected ones may be restreamed.
  static Status CheckNoRowsLost(
      const std::vector<std::string>& streamed, const std::vector<std::string>& expected) {
    const auto error = Format("Streamed $0, expected $1", streamed, expected);
    const std::unordered_set<std::string> streamed_set(streamed.begin(), streamed.end());
    const std::unordered_set<std::string> expected_set(expected.begin(), expected.end());
    for (const auto& row : expected) {
      SCHECK(streamed_set.contains(row), IllegalState, error);
    }
    const auto first_expected_id = std::stoi(expected.front());
    for (const auto& row : streamed) {
      SCHECK(
          expected_set.contains(row) || std::stoi(row) < first_expected_id, IllegalState, error);
    }
    return Status::OK();
  }

  Result<std::vector<std::string>> StreamRows(
      const std::string& slot_name, int last_id, IgnoreReadTime ignore_read_time) {
    std::vector<std::string> rows;
    RETURN_NOT_OK(StreamAndAcknowledge(
        slot_name, Format("value_$0", last_id), 120s, ignore_read_time, &rows));
    return rows;
  }

  // Streams the slot until a change contains needle, then acknowledges that transaction's commit.
  Status StreamAndAcknowledge(
      const std::string& slot_name, const std::string& needle, MonoDelta timeout,
      IgnoreReadTime ignore_read_time, std::vector<std::string>* inserted_rows) {
    return pgwrapper::StreamSlotAndAcknowledge(
        SlotConnStr(ignore_read_time), slot_name, kPubName, needle, timeout, inserted_rows);
  }

  std::string SlotConnStr(IgnoreReadTime ignore_read_time) {
    auto* ts = cluster_->tablet_server(0);
    auto conn_str = Format(
        "host=$0 port=$1 dbname=$2 user=postgres", ts->bind_host(), ts->ysql_port(), kDbName);
    // Needed after a PG11 -> PG15 upgrade; 2024.2 doesn't have the GUC.
    if (ignore_read_time) {
      conn_str += " options='-c yb_ignore_read_time_in_walsender=true'";
    }
    return conn_str;
  }

  // Streams the slot with wal2json until a transaction contains needle, then acknowledges that
  // transaction. wal2json sends each transaction as one message, appended to transactions.
  Status StreamWal2JsonAndAcknowledge(
      const std::string& slot_name, const std::string& needle, MonoDelta timeout,
      IgnoreReadTime ignore_read_time, std::vector<std::string>* transactions) {
    const auto conn_str = SlotConnStr(ignore_read_time) + " replication=database";
    pgwrapper::PGConnPtr conn(PQconnectdb(conn_str.c_str()));
    SCHECK_EQ(PQstatus(conn.get()), CONNECTION_OK, IllegalState, PQerrorMessage(conn.get()));
    pgwrapper::PGResultPtr result(PQexec(
        conn.get(), Format("START_REPLICATION SLOT $0 LOGICAL 0/0", slot_name).c_str()));
    SCHECK_EQ(
        PQresultStatus(result.get()), PGRES_COPY_BOTH, IllegalState, PQerrorMessage(conn.get()));

    // XLogData: 'w', start LSN, end LSN, send time, message. A message written at commit starts at
    // the transaction's end LSN.
    constexpr size_t kXLogDataHeaderSize = 25;
    constexpr size_t kStartLsnOffset = 1;
    std::optional<uint64_t> ack_lsn;
    auto deadline = CoarseMonoClock::now() + timeout;
    auto next_ack_time = CoarseMonoClock::now();
    while (CoarseMonoClock::now() < deadline) {
      char* buffer = nullptr;
      auto length = PQgetCopyData(conn.get(), &buffer, /*async=*/1);
      std::unique_ptr<char, decltype(&PQfreemem)> buffer_holder(buffer, &PQfreemem);
      if (length > 0) {
        std::string_view message(buffer, length);
        if (message[0] == 'w' && message.size() > kXLogDataHeaderSize) {
          auto payload = message.substr(kXLogDataHeaderSize);
          transactions->emplace_back(payload);
          if (!ack_lsn && payload.find(needle) != std::string_view::npos) {
            ack_lsn = BigEndian::Load64(message.data() + kStartLsnOffset);
            deadline = CoarseMonoClock::now() + 3s;
          }
        }
      } else if (length == 0) {
        SCHECK_GE(PQconsumeInput(conn.get()), 1, IllegalState, PQerrorMessage(conn.get()));
        SleepFor(10ms);
      } else {
        // Virtual WAL init errors arrive after COPY BOTH mode is entered.
        if (length == -1) {
          result.reset(PQgetResult(conn.get()));
        }
        return STATUS(IllegalState, PQerrorMessage(conn.get()));
      }
      if (ack_lsn && CoarseMonoClock::now() >= next_ack_time) {
        RETURN_NOT_OK(pgwrapper::SendStandbyStatusUpdate(conn.get(), *ack_lsn));
        next_ack_time = CoarseMonoClock::now() + 200ms;
      }
    }
    SCHECK_FORMAT(
        ack_lsn, TimedOut, "Slot $0 did not stream a transaction containing $1", slot_name,
        needle);
    return Status::OK();
  }

  // Creates a replication connection to the database.
  // ExternalMiniCluster doesn't have ConnectToDBWithReplication, so we create it manually.
  Result<pgwrapper::PGConn> ConnectToDBWithReplication(const std::string& db_name) {
    auto* ts = cluster_->tablet_server(0);
    auto settings = pgwrapper::PGConnSettings{
        .host = ts->bind_host(),
        .port = ts->ysql_port(),
        .dbname = db_name,
        .user = "postgres",
        .replication = "database"};
    return pgwrapper::PGConnBuilder(settings).Connect(/*simple_query_protocol=*/true);
  }
};

// TODO(#37894): after pg19 becomes master, remove DefaultBehaviorAfterUpgrade,
// FlagEnabledInOldVersion and RollbackBeforeFinalize. They are meaningful only with a
// 2024.2 (PG11) source.

// In 2024.x without the flag, USE_SNAPSHOT returns hybrid time format.
// After upgrade and finalization, EXPORT_SNAPSHOT returns snapshot ID format.
TEST_F(CdcUpgradeTest, DefaultBehaviorAfterUpgrade) {
  ASSERT_OK(StartClusterInOldVersion());
  ASSERT_OK(PrepareTableWithData());

  // Create replication slot in old version using USE_SNAPSHOT - should return hybrid time format
  const auto slot_name_before = "test_slot_before_upgrade";
  auto snapshot_name_before = ASSERT_RESULT(CreateReplicationSlotWithUseSnapshot(
      slot_name_before));
  LOG(INFO) << "Snapshot name before upgrade: " << snapshot_name_before;
  ASSERT_TRUE(IsHybridTimeFormat(snapshot_name_before))
      << "Expected hybrid time format before upgrade, got: " << snapshot_name_before;
  ASSERT_FALSE(IsSnapshotIdFormat(snapshot_name_before))
      << "Should not be snapshot ID format before upgrade";

  ASSERT_OK(UpgradeClusterToCurrentVersion(kNoDelayBetweenNodes, true));

  const auto slot_name_after = "test_slot_after_upgrade";
  auto snapshot_name_after = ASSERT_RESULT(CreateReplicationSlotWithExportSnapshot(
      slot_name_after, false));
  LOG(INFO) << "Snapshot name after upgrade: " << snapshot_name_after;
  ASSERT_TRUE(IsSnapshotIdFormat(snapshot_name_after))
      << "Expected snapshot ID format after upgrade, got: " << snapshot_name_after;
  ASSERT_FALSE(IsHybridTimeFormat(snapshot_name_after))
      << "Should not be hybrid time format after upgrade";
}

// In 2024.x with ysql_enable_pg_export_snapshot=true, EXPORT_SNAPSHOT returns snapshot ID format.
// After upgrade, EXPORT_SNAPSHOT still returns snapshot ID format.
TEST_F(CdcUpgradeTest, FlagEnabledInOldVersion) {

  ExternalMiniClusterOptions opts;
  opts.num_masters = 3;
  opts.num_tablet_servers = 3;

  AddUnDefOkAndSetFlag(
      opts.extra_tserver_flags, "allowed_preview_flags_csv", "ysql_enable_pg_export_snapshot");
  AddUnDefOkAndSetFlag(opts.extra_tserver_flags, "ysql_enable_pg_export_snapshot", "true");

  ASSERT_OK(StartClusterInOldVersion(opts));
  ASSERT_OK(PrepareTableWithData());

  const auto slot_name_before = "test_slot_flag_before";
  auto snapshot_name_before = ASSERT_RESULT(CreateReplicationSlotWithExportSnapshot(
      slot_name_before));
  LOG(INFO) << "Snapshot name before upgrade (with flag): " << snapshot_name_before;
  ASSERT_TRUE(IsSnapshotIdFormat(snapshot_name_before))
      << "Expected snapshot ID format with flag enabled, got: " << snapshot_name_before;

  ASSERT_OK(UpgradeClusterToCurrentVersion(kNoDelayBetweenNodes, true));

  const auto slot_name_after = "test_slot_flag_after";
  auto snapshot_name_after = ASSERT_RESULT(CreateReplicationSlotWithExportSnapshot(
      slot_name_after, false));
  LOG(INFO) << "Snapshot name after upgrade (with flag): " << snapshot_name_after;
  ASSERT_TRUE(IsSnapshotIdFormat(snapshot_name_after))
      << "Expected snapshot ID format after upgrade, got: " << snapshot_name_after;
}

// Start in 2024.x with USE_SNAPSHOT (hybrid time), upgrade without finalize, then rollback.
// After rollback, USE_SNAPSHOT should still return hybrid time format.
TEST_F(CdcUpgradeTest, RollbackBeforeFinalize) {
  ASSERT_OK(StartClusterInOldVersion());
  ASSERT_OK(PrepareTableWithData());

  // Create replication slot in old version using USE_SNAPSHOT - should return hybrid time format
  const auto slot_name_before = "test_slot_before_rollback";
  auto snapshot_name_before = ASSERT_RESULT(CreateReplicationSlotWithUseSnapshot(
      slot_name_before));
  LOG(INFO) << "Snapshot name before upgrade: " << snapshot_name_before;
  ASSERT_TRUE(IsHybridTimeFormat(snapshot_name_before))
      << "Expected hybrid time format before upgrade, got: " << snapshot_name_before;

  // Upgrade to latest version WITHOUT finalization
  ASSERT_OK(UpgradeClusterToCurrentVersion(kNoDelayBetweenNodes, false));

  ASSERT_OK(RollbackClusterToOldVersion());

  // Create replication slot after rollback using USE_SNAPSHOT - should return hybrid time format
  const auto slot_name_after_rollback = "test_slot_after_rollback";
  auto snapshot_name_after_rollback = ASSERT_RESULT(CreateReplicationSlotWithUseSnapshot(
      slot_name_after_rollback));
  LOG(INFO) << "Snapshot name after rollback: " << snapshot_name_after_rollback;
  ASSERT_TRUE(IsHybridTimeFormat(snapshot_name_after_rollback))
      << "Expected hybrid time format after rollback, got: " << snapshot_name_after_rollback;
  ASSERT_FALSE(IsSnapshotIdFormat(snapshot_name_after_rollback))
      << "Should not be snapshot ID format after rollback";
}

// A pub-refresh slot reads the tables it streams as of refresh times it decides one interval
// ahead. If a refresh time falls inside the catalog upgrade of a PG11 -> PG15 upgrade, the refresh
// reads a catalog that the upgrade has restored only in part. Changes to the tables restored after
// that time must still be streamed.
void CdcUpgradeTest::TestPubRefreshInsideCatalogRestore(SlotTables slot_tables) {
  constexpr auto kSlot = "test_slot";
  constexpr auto kDoneMarker = "done_marker";
  const bool pgoutput = slot_tables != SlotTables::kNoPublication;

  // Streams until a change contains needle, and returns the table-tagged values streamed.
  auto stream = [this, pgoutput, slot = std::string(kSlot)](
                    const std::string& needle, MonoDelta timeout,
                    IgnoreReadTime ignore_read_time) -> Result<std::unordered_set<std::string>> {
    std::vector<std::string> messages;
    RETURN_NOT_OK(
        pgoutput ? StreamAndAcknowledge(slot, needle, timeout, ignore_read_time, &messages)
                 : StreamWal2JsonAndAcknowledge(slot, needle, timeout, ignore_read_time, &messages));
    const std::regex tagged_value(Format("($0|$1)_[0-9]+", kEarlyTable, kLateTable));
    std::unordered_set<std::string> values;
    for (const auto& message : messages) {
      for (std::sregex_iterator it(message.begin(), message.end(), tagged_value), end; it != end;
           ++it) {
        values.insert(it->str());
      }
    }
    return values;
  };

  ExternalMiniClusterOptions opts;
  opts.num_masters = 3;
  opts.num_tablet_servers = 3;
  // The slot then decides its next refresh time about when it stops streaming, before the upgrade.
  AddUnDefOkAndSetFlag(
      opts.extra_tserver_flags, "cdcsdk_publication_list_refresh_interval_secs", "1");
  // Transactional DDL decoding reads the catalog as of each change's commit time, which for a
  // change committed before the catalog upgrade is before the catalog existed; wal2json then crashes
  // the walsender. Keep it off, so that only the publication refresh reads a partial catalog.
  for (auto* flags : {&opts.extra_master_flags, &opts.extra_tserver_flags}) {
    AddUnDefOkAndSetFlag(*flags, "ysql_yb_enable_replication_slot_transactional_ddl", "false");
  }
  ASSERT_OK(StartClusterInOldVersion(opts));

  auto conn = ASSERT_RESULT(cluster_->ConnectToDB(kDbName));
  for (const auto* table : {kEarlyTable, kLateTable}) {
    ASSERT_OK(conn.ExecuteFormat("CREATE TABLE $0 (id INT PRIMARY KEY, value TEXT)", table));
    if (pgoutput) {
      // pgoutput doesn't support YB's default replica identity, CHANGE.
      ASSERT_OK(conn.ExecuteFormat("ALTER TABLE $0 REPLICA IDENTITY DEFAULT", table));
    }
  }
  if (pgoutput) {
    ASSERT_OK(conn.ExecuteFormat(
        "CREATE PUBLICATION $0 FOR $1", kPubName,
        slot_tables == SlotTables::kPubForAllTables
            ? "ALL TABLES" : Format("TABLE $0, $1", kEarlyTable, kLateTable)));
  }
  ASSERT_OK(ResultToStatus(
      CreateReplicationSlotWithUseSnapshot(kSlot, pgoutput ? "pgoutput" : "wal2json")));
  ASSERT_OK(InsertTaggedRows(conn, kLateTable, 1, 10));
  ASSERT_OK(InsertTaggedRows(conn, kEarlyTable, 1, 10));
  ASSERT_OK(ResultToStatus(stream(Format("$0_10", kEarlyTable), 60s, IgnoreReadTime::kFalse)));

  // As in the report, write to both tables throughout the upgrade.
  std::vector<int> written_early;
  std::vector<int> written_late;
  TestThreadHolder writer;
  writer.AddThreadFunctor([this, &stop = writer.stop_flag(), &written_early, &written_late] {
    std::optional<pgwrapper::PGConn> writer_conn;
    for (int id = 11; !stop.load(std::memory_order_acquire); ++id) {
      if (!writer_conn) {
        auto result = cluster_->ConnectToDB(kDbName);
        if (!result.ok()) {
          SleepFor(100ms);
          continue;
        }
        writer_conn = std::move(*result);
      }
      bool ok = true;
      for (auto [table, written] :
           {std::pair{kEarlyTable, &written_early}, std::pair{kLateTable, &written_late}}) {
        if (InsertTaggedRows(*writer_conn, table, id, id).ok()) {
          written->push_back(id);
        } else {
          ok = false;
        }
      }
      if (!ok) {
        writer_conn.reset();
      }
      SleepFor(50ms);
    }
  });

  const auto before_upgrade = HybridTime::FromMicros(GetCurrentTimeMicros());
  ASSERT_OK(UpgradeClusterToCurrentVersion(kNoDelayBetweenNodes, /*auto_finalize=*/false));
  const auto after_upgrade = HybridTime::FromMicros(GetCurrentTimeMicros());
  ASSERT_OK(FinalizeUpgrade());
  writer.Stop();
  ASSERT_FALSE(written_late.empty());
  conn = ASSERT_RESULT(cluster_->ConnectToDB(kDbName));
  ASSERT_OK(conn.ExecuteFormat("INSERT INTO $0 VALUES (0, '$1')", kEarlyTable, kDoneMarker));

  // A refresh time at which the catalog upgrade has restored what puts the early table in the
  // slot's table list, but not what puts the late one in it.
  const auto* restored_query = slot_tables == SlotTables::kPubForTableList
      ? "SELECT count(*) FROM pg_publication_rel JOIN pg_class ON prrelid = pg_class.oid "
        "WHERE relname = '$0'"
      : "SELECT count(*) FROM pg_class WHERE relname = '$0'";
  const auto early_restored = ASSERT_RESULT(FindFirstTimeCounted(
      Format(restored_query, kEarlyTable), before_upgrade, after_upgrade));
  const auto late_restored = ASSERT_RESULT(FindFirstTimeCounted(
      Format(restored_query, kLateTable), before_upgrade, after_upgrade));
  ASSERT_LT(early_restored, late_restored);
  // Just before the late table's row: by then the upgrade has restored all of the early table.
  // Inside the early table's own restore, the walsender would decode it from a partial catalog.
  const auto refresh_time = late_restored.ToUint64() - 1;

  // The slot's next refresh is at its last decided refresh time plus the interval.
  const auto last_decided = ASSERT_RESULT(GetLastDecidedPubRefreshTime(kSlot));
  LOG(INFO) << "Last decided pub refresh time: " << HybridTime(last_decided)
            << ", restored " << kEarlyTable << ": " << early_restored << ", restored "
            << kLateTable << ": " << late_restored << ", refresh time: "
            << HybridTime(refresh_time);
  ASSERT_LT(last_decided, refresh_time);
  ASSERT_OK(cluster_->SetFlagOnTServers(
      "TEST_cdcsdk_publication_list_refresh_interval_ht_delta",
      ToString(refresh_time - last_decided)));

  const auto streamed = ASSERT_RESULT(stream(kDoneMarker, 300s, IgnoreReadTime::kTrue));
  ASSERT_GE(ASSERT_RESULT(GetLastDecidedPubRefreshTime(kSlot)), refresh_time);

  auto not_streamed = [&streamed](const std::string& table, const std::vector<int>& written) {
    std::vector<int> result;
    for (auto id : written) {
      if (!streamed.contains(Format("$0_$1", table, id))) {
        result.push_back(id);
      }
    }
    return result;
  };
  const auto early_not_streamed = not_streamed(kEarlyTable, written_early);
  const auto late_not_streamed = not_streamed(kLateTable, written_late);
  ASSERT_TRUE(early_not_streamed.empty() && late_not_streamed.empty())
      << kEarlyTable << ": " << early_not_streamed.size() << " of " << written_early.size()
      << " written rows not streamed " << AsString(early_not_streamed) << "; " << kLateTable
      << ": " << late_not_streamed.size() << " of " << written_late.size()
      << " written rows not streamed " << AsString(late_not_streamed);
}

TEST_F(CdcUpgradeTest, PubRefreshInsideCatalogRestoreForAllTables) {
  TestPubRefreshInsideCatalogRestore(SlotTables::kPubForAllTables);
}

TEST_F(CdcUpgradeTest, PubRefreshInsideCatalogRestoreForTableList) {
  TestPubRefreshInsideCatalogRestore(SlotTables::kPubForTableList);
}

// As in the report: wal2json takes no publication, so the slot streams every table.
TEST_F(CdcUpgradeTest, PubRefreshInsideCatalogRestoreWithoutPublication) {
  TestPubRefreshInsideCatalogRestore(SlotTables::kNoPublication);
}

// A slot created on 2026.1 lacks the catalog tables that transactional DDLs are decoded from.
void CdcUpgradeTest::TestImplicitSlotDecodesTxnDdlAfterUpgrade() {
  ASSERT_OK(StartClusterInOldVersion());
  ASSERT_OK(PrepareTableWithData());
  constexpr auto kSlot = "implicit_slot";
  ASSERT_OK(CreatePublicationAndSlots({kSlot}));
  ASSERT_TRUE(ASSERT_RESULT(GetSlotStream(kSlot)).second);

  ASSERT_OK(InsertRows(11, 20));
  ASSERT_OK(CheckNoRowsLost(
      ASSERT_RESULT(StreamRows(kSlot, 20, IgnoreReadTime::kFalse)),
      ExpectedRows(11, 20, WithNewCol::kFalse)));

  EnableTxnDdlInCurrentVersion();
  ASSERT_OK(UpgradeClusterToCurrentVersion(kNoDelayBetweenNodes, /*auto_finalize=*/false));

  ASSERT_OK(InsertRows(21, 25));
  ASSERT_OK(CheckNoRowsLost(
      ASSERT_RESULT(StreamRows(kSlot, 25, IgnoreReadTime::kFalse)),
      ExpectedRows(21, 25, WithNewCol::kFalse)));
  auto conn = ASSERT_RESULT(cluster_->ConnectToDB(kDbName));
  ASSERT_OK(conn.ExecuteFormat("ALTER TABLE $0 ADD COLUMN new_col INT", kTableName));
  ASSERT_OK(conn.ExecuteFormat("INSERT INTO $0 VALUES (26, 'value_26', 26)", kTableName));

  ASSERT_OK(FinalizeUpgrade());
  ASSERT_NOK_STR_CONTAINS(
      StreamAndAcknowledge(kSlot, "value_26", 60s, IgnoreReadTime::kTrue, nullptr),
      "prepare_replication_slots_for_transactional_ddl");
  ASSERT_OK(PrepareSlotForTxnDdl(kSlot));

  conn = ASSERT_RESULT(cluster_->ConnectToDB(kDbName));
  // DROP COLUMN changes pg_attribute but not pg_class, so the slot sees it only through the
  // catalog tables added to its stream.
  ASSERT_OK(conn.Execute("BEGIN"));
  ASSERT_OK(conn.ExecuteFormat("ALTER TABLE $0 DROP COLUMN new_col", kTableName));
  ASSERT_OK(conn.ExecuteFormat("INSERT INTO $0 VALUES (27, 'value_27')", kTableName));
  ASSERT_OK(conn.Execute("COMMIT"));
  // A transactional DDL that is rolled back must not change the schema the slot streams.
  ASSERT_OK(conn.Execute("BEGIN"));
  ASSERT_OK(conn.ExecuteFormat("ALTER TABLE $0 ADD COLUMN aborted_col INT", kTableName));
  ASSERT_OK(conn.Execute("ROLLBACK"));
  ASSERT_OK(conn.ExecuteFormat("INSERT INTO $0 VALUES (28, 'value_28')", kTableName));

  auto expected_rows = ExpectedRows(26, 26, WithNewCol::kTrue);
  expected_rows.push_back("27,value_27");
  expected_rows.push_back("28,value_28");
  ASSERT_OK(CheckNoRowsLost(
      ASSERT_RESULT(StreamRows(kSlot, 28, IgnoreReadTime::kTrue)), expected_rows));
}

// A pub-refresh slot paused before finalize is converted to an implicit slot, which then decodes
// DDL committed while it was paused. A pub-refresh slot that wasn't paused becomes unusable.
void CdcUpgradeTest::TestPausedPubRefreshSlotConvertedToImplicit() {
  constexpr auto kSlot = "pub_refresh_slot";
  constexpr auto kUnpausedSlot = "unpaused_pub_refresh_slot";
  ASSERT_NO_FATALS(CreatePubRefreshSlotsAndUpgrade({kSlot, kUnpausedSlot}));

  ASSERT_OK(InsertRows(21, 25));
  ASSERT_OK(RunYbAdmin("set_replication_slot_catalog_barrier", kSlot));
  ASSERT_OK(cluster_->SetFlagOnTServers("cdcsdk_update_restart_time_interval_secs", "1"));
  ASSERT_OK(CheckNoRowsLost(
      ASSERT_RESULT(StreamRows(kSlot, 25, IgnoreReadTime::kTrue)),
      ExpectedRows(21, 25, WithNewCol::kFalse)));
  // The slot's restart time reaches the barrier time only while a consumer streams it. Nothing
  // committed after the barrier is streamed, so this consumer times out.
  TestThreadHolder thread_holder;
  thread_holder.AddThreadFunctor([this] {
    ASSERT_NOK(StreamAndAcknowledge(kSlot, "value_26", 60s, IgnoreReadTime::kTrue, nullptr));
  });
  ASSERT_OK(RunYbAdmin("pause_replication_slot", kSlot));
  thread_holder.JoinAll();
  const auto [barrier_ht, restart_ht] = ASSERT_RESULT(GetBarrierAndRestartTime(kSlot));
  ASSERT_EQ(restart_ht, barrier_ht);

  auto conn = ASSERT_RESULT(cluster_->ConnectToDB(kDbName));
  ASSERT_OK(conn.ExecuteFormat("ALTER TABLE $0 ADD COLUMN new_col INT", kTableName));
  ASSERT_OK(conn.ExecuteFormat("INSERT INTO $0 VALUES (26, 'value_26', 26)", kTableName));

  ASSERT_OK(FinalizeUpgrade());
  ASSERT_OK(RunYbAdmin("prepare_replication_slots_for_transactional_ddl", ""));
  ASSERT_NOK_STR_CONTAINS(
      StreamAndAcknowledge(kUnpausedSlot, "value_26", 60s, IgnoreReadTime::kTrue, nullptr),
      "is unusable");
  ASSERT_TRUE(ASSERT_RESULT(GetSlotStream(kSlot)).second);
  ASSERT_TRUE(ASSERT_RESULT(HasTxnDdlCatalogTables(kSlot)));

  conn = ASSERT_RESULT(cluster_->ConnectToDB(kDbName));
  ASSERT_OK(conn.Execute("BEGIN"));
  ASSERT_OK(conn.ExecuteFormat("ALTER TABLE $0 DROP COLUMN new_col", kTableName));
  ASSERT_OK(conn.ExecuteFormat("INSERT INTO $0 VALUES (27, 'value_27')", kTableName));
  ASSERT_OK(conn.Execute("COMMIT"));
  ASSERT_OK(conn.Execute("BEGIN"));
  ASSERT_OK(conn.ExecuteFormat("ALTER TABLE $0 ADD COLUMN aborted_col INT", kTableName));
  ASSERT_OK(conn.Execute("ROLLBACK"));
  ASSERT_OK(conn.ExecuteFormat("INSERT INTO $0 VALUES (28, 'value_28')", kTableName));

  auto expected_rows = ExpectedRows(26, 26, WithNewCol::kTrue);
  expected_rows.push_back("27,value_27");
  expected_rows.push_back("28,value_28");
  ASSERT_OK(CheckNoRowsLost(
      ASSERT_RESULT(StreamRows(kSlot, 28, IgnoreReadTime::kTrue)), expected_rows));
}

class CdcUpgradeFrom2026_1Test : public CdcUpgradeTest {
 public:
  CdcUpgradeFrom2026_1Test() : CdcUpgradeTest(kBuild_2_31_0_1900) {}
};

TEST_F(CdcUpgradeFrom2026_1Test, ImplicitSlotDecodesTxnDdlAfterUpgrade) {
  TestImplicitSlotDecodesTxnDdlAfterUpgrade();
}

TEST_F(CdcUpgradeFrom2026_1Test, PausedPubRefreshSlotConvertedToImplicit) {
  TestPausedPubRefreshSlotConvertedToImplicit();
}

}  // namespace yb
