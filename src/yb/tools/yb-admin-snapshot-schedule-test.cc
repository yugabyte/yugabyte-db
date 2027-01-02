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

#include <signal.h>

#include <algorithm>
#include <atomic>
#include <future>
#include <optional>
#include <memory>
#include <string>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

#include "yb/client/client_fwd.h"
#include "yb/client/namespace_info.h"
#include "yb/client/ql-dml-test-base.h"
#include "yb/client/table_handle.h"
#include "yb/client/table_info.h"
#include "yb/client/yb_table_name.h"

#include "yb/common/colocated_util.h"
#include "yb/common/common_types.pb.h"
#include "yb/common/json_util.h"

#include "yb/common/snapshot.h"
#include "yb/gutil/logging-inl.h"

#include "yb/gutil/strings/split.h"
#include "yb/integration-tests/cql_test_util.h"
#include "yb/integration-tests/external_mini_cluster.h"
#include "yb/integration-tests/load_balancer_test_util.h"

#include "yb/master/master_admin.proxy.h"
#include "yb/master/master_backup.proxy.h"
#include "yb/master/master_client.pb.h"
#include "yb/master/master_ddl.proxy.h"
#include "yb/master/master_defaults.h"
#include "yb/master/master_util.h"

#include "yb/rpc/rpc_controller.h"

#include "yb/tools/admin-test-base.h"
#include "yb/tools/test_admin_client.h"

#include "yb/tserver/tserver_admin.proxy.h"
#include "yb/tserver/tserver_service.proxy.h"

#include "yb/util/backoff_waiter.h"
#include "yb/util/date_time.h"
#include "yb/util/debug-util.h"
#include "yb/util/format.h"
#include "yb/util/monotime.h"
#include "yb/util/random_util.h"
#include "yb/util/range.h"
#include "yb/util/scope_exit.h"
#include "yb/util/split.h"
#include "yb/util/status_format.h"
#include "yb/util/stol_utils.h"
#include "yb/util/test_thread_holder.h"
#include "yb/util/tsan_util.h"

#include "yb/yql/pgwrapper/libpq_utils.h"

DECLARE_uint64(max_clock_skew_usec);
DECLARE_int32(num_tablet_servers);
DECLARE_int32(num_replicas);

using yb::common::GetMember;
using yb::common::GetMemberAsStr;
using yb::common::GetMemberAsArray;
using yb::common::PrettyWriteRapidJsonToString;
using yb::master::IncludeInactive;

namespace yb::tools {

namespace {

const std::string kClusterName = "yugacluster";
const std::string kTablegroupName = "ysql_tg";

constexpr auto kInterval = 6s;
constexpr auto kRetention = RegularBuildVsDebugVsSanitizers(12min, 20min, 12min);
constexpr auto kHistoryRetentionIntervalSec = 5;
constexpr auto kCleanupSplitTabletsInterval = 1s;
const std::string sys_catalog_snapshot_path = "/opt/yb-build/ysql-sys-catalog-snapshots/";
constexpr char oldest_sys_catalog_snapshot_name[] =
    "initial_sys_catalog_snapshot_2.33.0.0-b129";
constexpr char pg11_old_sys_catalog_snapshot_name[] =
    "initial_sys_catalog_snapshot_2.0.9.0";

Result<double> MinuteStringToSeconds(const std::string_view& min_str) {
  std::vector<Slice> args;
  RETURN_NOT_OK(yb::util::SplitArgs(min_str, &args));
  return MonoDelta::FromMinutes(VERIFY_RESULT(CheckedStold(args[0]))).ToSeconds();
}

Result<size_t> GetTabletCount(
    TestAdminClient* client, IncludeInactive include_inactive = IncludeInactive::kFalse) {
  auto tablets = VERIFY_RESULT(client->GetTabletLocations(
      client::kTableName.namespace_name(), client::kTableName.table_name(), include_inactive));
  LOG(INFO) << "Number of tablets: " << tablets.size();
  return tablets.size();
}

Result<std::vector<master::TabletLocationsPB>> GetTablets(
    TestAdminClient* client, IncludeInactive include_inactive = IncludeInactive::kFalse) {
  return client->GetTabletLocations(
      client::kTableName.namespace_name(), client::kTableName.table_name(), include_inactive);
}

} // namespace

YB_DEFINE_ENUM(YsqlColocationConfig, (kNotColocated)(kDBColocated)(kTablegroup));

class YbAdminSnapshotScheduleTest : public AdminTestBase {
 public:
  Result<rapidjson::Document> GetSnapshotSchedule(
      const std::string& id = std::string()) {
    auto deadline = CoarseMonoClock::now() + 10s * kTimeMultiplier;
    for (;;) {
      auto result = id.empty() ? CallJsonAdmin("list_snapshot_schedules")
                               : CallJsonAdmin("list_snapshot_schedules", id);
      if (!result.ok()) {
        if (result.status().ToString().find("Not the leader") != std::string::npos &&
            CoarseMonoClock::now() < deadline) {
          continue;
        }
        return result.status();
      }

      auto schedules = VERIFY_RESULT(GetMemberAsArray(*result, "schedules"));
      if (schedules.Empty()) {
        return STATUS(NotFound, "Snapshot schedule not found");
      }
      SCHECK_EQ(schedules.Size(), 1U, NotFound, "Wrong schedules number");
      rapidjson::Document document;
      document.CopyFrom(schedules[0], document.GetAllocator());
      return document;
    }
  }

  Result<rapidjson::Document> ListSnapshots() {
    auto out = VERIFY_RESULT(CallJsonAdmin("list_snapshots", "JSON"));
    rapidjson::Document result;
    result.CopyFrom(
        VERIFY_RESULT(GetMember(out, "snapshots")).get(), result.GetAllocator());
    return result;
  }

  Result<rapidjson::Document> WaitScheduleSnapshot(
      MonoDelta duration, const std::string& id = std::string(), uint32_t num_snapshots = 1) {
    rapidjson::Document result;
    RETURN_NOT_OK(WaitFor([this, id, num_snapshots, &result]() -> Result<bool> {
      // If there's a master leader failover then we should wait for the next cycle.
      auto schedule = VERIFY_RESULT(GetSnapshotSchedule(id));
      auto snapshots = VERIFY_RESULT(GetMemberAsArray(schedule, "snapshots"));
      if (snapshots.Size() < num_snapshots) {
        return false;
      }
      result.CopyFrom(snapshots[snapshots.Size() - 1], result.GetAllocator());
      return true;
    }, duration, "Wait schedule snapshot"));

    // Wait for the present time to become at-least the time chosen by the first snapshot.
    std::string snapshot_time_string{VERIFY_RESULT(GetMemberAsStr(result, "snapshot_time"))};
    HybridTime snapshot_ht = VERIFY_RESULT(HybridTime::ParseHybridTime(snapshot_time_string));

    RETURN_NOT_OK(WaitFor([&snapshot_ht]() -> Result<bool> {
      Timestamp current_time(VERIFY_RESULT(WallClock()->Now()).time_point);
      HybridTime current_ht = HybridTime::FromMicros(current_time.ToInt64());
      return snapshot_ht <= current_ht;
    }, duration, "Wait Snapshot Time Elapses"));
    return result;
  }

  Status WaitNewSnapshot(const std::string& id = {}) {
    LOG(INFO) << "WaitNewSnapshot, schedule id: " << id;
    std::string last_snapshot_id;
    return WaitFor([this, &id, &last_snapshot_id]() -> Result<bool> {
      // If there's a master leader failover then we should wait for the next cycle.
      auto schedule = VERIFY_RESULT(GetSnapshotSchedule(id));
      auto snapshots = VERIFY_RESULT(GetMemberAsArray(schedule, "snapshots"));
      if (snapshots.Empty()) {
        return false;
      }
      auto snapshot_id = VERIFY_RESULT(
          GetMemberAsStr(snapshots[snapshots.Size() - 1], "id"));
      LOG(INFO) << "WaitNewSnapshot, last snapshot id: " << snapshot_id;
      if (last_snapshot_id.empty()) {
        last_snapshot_id = snapshot_id;
        return false;
      }
      return last_snapshot_id != snapshot_id;
    }, kInterval * 5, "Wait new schedule snapshot");
  }

  // A tablet's history cutoff stops at the latest snapshot of the schedule that the tablet has
  // created. The schedule lists a snapshot while it is still being created, so wait for it to
  // complete, which moves the cutoff of every tablet to the time of that snapshot.
  Status WaitLastSnapshotComplete(const std::string& schedule_id) {
    auto schedule = VERIFY_RESULT(GetSnapshotSchedule(schedule_id));
    auto snapshots = VERIFY_RESULT(GetMemberAsArray(schedule, "snapshots"));
    std::string snapshot_id{VERIFY_RESULT(GetMemberAsStr(snapshots[snapshots.Size() - 1], "id"))};
    return WaitFor([this, &snapshot_id]() -> Result<bool> {
      auto snapshots_json = VERIFY_RESULT(ListSnapshots());
      for (const auto& snapshot : snapshots_json.GetArray()) {
        if (VERIFY_RESULT(GetMemberAsStr(snapshot, "id")) == snapshot_id) {
          return VERIFY_RESULT(GetMemberAsStr(snapshot, "state")) == "COMPLETE";
        }
      }
      return false;
    }, 60s * kTimeMultiplier, "Wait for the last snapshot to complete");
  }

  // Moves the history cutoff past everything written before this call.
  Status WaitNewCompleteSnapshot(const std::string& schedule_id) {
    RETURN_NOT_OK(WaitNewSnapshot(schedule_id));
    return WaitLastSnapshotComplete(schedule_id);
  }

  Result<std::string> StartRestoreSnapshotSchedule(
      const std::string& schedule_id, Timestamp restore_at) {
    auto out = VERIFY_RESULT(CallJsonAdmin(
        "restore_snapshot_schedule", schedule_id, restore_at.ToFormattedString(),
        "--timeout_ms", std::to_string(600000 * kTimeMultiplier)));
    std::string restoration_id{VERIFY_RESULT(GetMemberAsStr(out, "restoration_id"))};
    LOG(INFO) << "Restoration id: " << restoration_id;
    return restoration_id;
  }

  virtual Status RestoreSnapshotSchedule(const std::string& schedule_id, Timestamp restore_at) {
    return WaitRestorationDone(
        VERIFY_RESULT(StartRestoreSnapshotSchedule(schedule_id, restore_at)),
        40s * kTimeMultiplier);
  }

  Status WaitRestorationDone(const std::string& restoration_id, MonoDelta timeout) {
    return WaitFor([this, restoration_id]() -> Result<bool> {
      auto out_result = CallJsonAdmin("list_snapshot_restorations", restoration_id);
      // If there's a master leader failover then we should wait for the next cycle.
      if (!out_result.ok()) {
        if (out_result.status().ToString().find("Not the leader") !=
            std::string::npos) {
          return false;
        }
        return out_result.status();
      }
      LOG(INFO) << "Restorations: " << PrettyWriteRapidJsonToString(*out_result);
      const auto restorations = VERIFY_RESULT(GetMemberAsArray(*out_result, "restorations"));
      SCHECK_EQ(restorations.Size(), 1U, IllegalState, "Wrong restorations number");
      auto id = VERIFY_RESULT(GetMemberAsStr(restorations[0], "id"));
      SCHECK_EQ(id, restoration_id, IllegalState, "Wrong restoration id");
      std::string state_str{VERIFY_RESULT(GetMemberAsStr(restorations[0], "state"))};
      master::SysSnapshotEntryPB::State state;
      if (!master::SysSnapshotEntryPB_State_Parse(state_str, &state)) {
        return STATUS_FORMAT(IllegalState, "Failed to parse restoration state: $0", state_str);
      }
      if (state == master::SysSnapshotEntryPB::RESTORING) {
        return false;
      }
      if (state == master::SysSnapshotEntryPB::RESTORED) {
        return true;
      }
      return STATUS_FORMAT(IllegalState, "Unexpected restoration state: $0",
                           master::SysSnapshotEntryPB_State_Name(state));
    }, timeout, "Wait restoration complete");
  }

  Result<std::vector<std::string>> GetAllRestorationIds() {
    auto out = VERIFY_RESULT(CallJsonAdmin("list_snapshot_restorations"));
    LOG(INFO) << "Restorations: " << PrettyWriteRapidJsonToString(out);
    const auto restorations = VERIFY_RESULT(GetMemberAsArray(out, "restorations"));
    std::vector<std::string> res;
    res.reserve(restorations.Size());
    res.emplace_back(VERIFY_RESULT(GetMemberAsStr(restorations[0], "id")));
    return res;
  }

  Status CloneAndWait(
      const std::string& source_namespace, const std::string& target_namespace_name,
      const MonoDelta& timeout, auto... other_clone_args) {
    auto out = VERIFY_RESULT(CallJsonAdmin(
        "clone_namespace", source_namespace, target_namespace_name,
        other_clone_args...));
    std::string source_namespace_id{VERIFY_RESULT(GetMemberAsStr(out, "source_namespace_id"))};
    std::string seq_no{VERIFY_RESULT(GetMemberAsStr(out, "seq_no"))};

    return WaitFor([&]() -> Result<bool> {
      auto out = CallJsonAdmin("list_clones", source_namespace_id, seq_no);
      if (!out.ok()) {
        LOG(WARNING) << "Failed to list clones: " << out.status();
        return false;
      }
      const auto entries = out->GetArray();
      SCHECK_EQ(entries.Size(), 1, IllegalState, "Wrong number of entries. Expected 1");
      auto state = master::SysCloneStatePB::CLONE_SCHEMA_STARTED;
      master::SysCloneStatePB::State_Parse(
          std::string(VERIFY_RESULT(GetMemberAsStr(entries[0], "aggregate_state"))), &state);
      if (state == master::SysCloneStatePB::ABORTED) {
        return STATUS_FORMAT(
            Aborted, "Clone aborted: $0", common::PrettyWriteRapidJsonToString(entries[0]));
      }
      return state == master::SysCloneStatePB::COMPLETE;
    }, timeout * kTimeMultiplier, "Wait for clone to complete");
  }

  // Brings up a cluster with a ysql database holding one row and a snapshot schedule over it,
  // which is the minimum a clone needs as a source.
  Status PrepareCloneSource(const std::string& source_db) {
    RETURN_NOT_OK(PrepareCommon());
    RETURN_NOT_OK(cluster_->SetFlagOnMasters("enable_db_clone", "true"));

    auto conn = VERIFY_RESULT(PgConnect());
    RETURN_NOT_OK(conn.ExecuteFormat("CREATE DATABASE $0", source_db));
    auto source_conn = VERIFY_RESULT(PgConnect(source_db));
    RETURN_NOT_OK(source_conn.Execute("CREATE TABLE test_table (key INT PRIMARY KEY, value TEXT)"));
    RETURN_NOT_OK(source_conn.Execute("INSERT INTO test_table VALUES (1, 'one')"));

    RETURN_NOT_OK(CreateSnapshotScheduleAndWaitSnapshot(
        "ysql." + source_db, kInterval, kRetention));
    return Status::OK();
  }

  Status PrepareCommon() {
    LOG(INFO) << "Create cluster";
    CreateCluster(kClusterName, ExtraTSFlags(), ExtraMasterFlags());

    LOG(INFO) << "Create client";
    client_ = VERIFY_RESULT(CreateClient());
    test_admin_client_ = std::make_unique<TestAdminClient>(cluster_.get(), client_.get());

    return Status::OK();
  }

  virtual std::vector<std::string> ExtraTSFlags() {
    return { Format("--timestamp_history_retention_interval_sec=$0", HistoryRetentionIntervalSec()),
             "--history_cutoff_propagation_interval_ms=1000",
             "--enable_automatic_tablet_splitting=true",
             Format("--cleanup_split_tablets_interval_sec=$0",
                      MonoDelta(kCleanupSplitTabletsInterval).ToSeconds()) };
  }

  virtual int HistoryRetentionIntervalSec() {
    return kHistoryRetentionIntervalSec;
  }

  virtual std::vector<std::string> ExtraMasterFlags() {
    // To speed up tests.
    return {
             "--snapshot_coordinator_cleanup_delay_ms=1000",
             "--snapshot_coordinator_poll_interval_ms=500",
             "--enable_automatic_tablet_splitting=true",
             "--enable_transactional_ddl_gc=false",
           };
  }

  Result<std::string> PrepareQl(MonoDelta interval = kInterval, MonoDelta retention = kRetention) {
    RETURN_NOT_OK(PrepareCommon());

    LOG(INFO) << "Create namespace";
    RETURN_NOT_OK(client_->CreateNamespaceIfNotExists(
        client::kTableName.namespace_name(), client::kTableName.namespace_type()));

    return CreateSnapshotScheduleAndWaitSnapshot(
        client::kTableName.namespace_name(), interval, retention);
  }

  Result<std::string> CreateSnapshotScheduleAndWaitSnapshot(
      const std::string& filter, MonoDelta interval, MonoDelta retention) {
    LOG(INFO) << "Create snapshot schedule";
    std::string schedule_id = VERIFY_RESULT(CreateSnapshotSchedule(
        interval, retention, filter));

    LOG(INFO) << "Wait snapshot schedule";
    RETURN_NOT_OK(WaitScheduleSnapshot(30s, schedule_id));

    return schedule_id;
  }

  Result<std::string> PreparePg(
      YsqlColocationConfig colocation = YsqlColocationConfig::kNotColocated,
      MonoDelta interval = kInterval, MonoDelta retention = kRetention) {
    if (!cluster_) {
      RETURN_NOT_OK(PrepareCommon());
    }

    auto conn = VERIFY_RESULT(PgConnect());
    switch (colocation) {
      case YsqlColocationConfig::kNotColocated:
        RETURN_NOT_OK(conn.ExecuteFormat(
            "CREATE DATABASE $0", client::kTableName.namespace_name()));
        break;
      case YsqlColocationConfig::kDBColocated:
        RETURN_NOT_OK(conn.ExecuteFormat(
            "CREATE DATABASE $0 WITH COLOCATION=TRUE", client::kTableName.namespace_name()));
        break;
      case YsqlColocationConfig::kTablegroup:
        RETURN_NOT_OK(conn.ExecuteFormat(
            "CREATE TABLEGROUP $0", kTablegroupName));

        RETURN_NOT_OK(conn.ExecuteFormat(
            "CREATE DATABASE $0", client::kTableName.namespace_name()));
        auto test_ns_conn = VERIFY_RESULT(PgConnect(client::kTableName.namespace_name()));
        RETURN_NOT_OK(test_ns_conn.ExecuteFormat(
            "CREATE TABLEGROUP $0", kTablegroupName));
    }

    return CreateSnapshotScheduleAndWaitSnapshot(
        "ysql." + client::kTableName.namespace_name(), interval, retention);
  }

  Result<std::string> CreateYsqlSnapshotSchedule(
      const std::string& table_name, MonoDelta interval, MonoDelta retention) {
    return CreateSnapshotSchedule(interval, retention, "ysql." + table_name);
  }

  Result<std::string> CreateYcqlSnapshotSchedule(
      const std::string& table_name, MonoDelta interval, MonoDelta retention) {
    return CreateSnapshotSchedule(interval, retention, "ycql." + table_name);
  }

  Result<pgwrapper::PGConn> PgConnect(const std::string& db_name = std::string()) {
    auto* ts = cluster_->tablet_server(
        RandomUniformInt<size_t>(0, cluster_->num_tablet_servers() - 1));
    return pgwrapper::PGConnBuilder({
      .host = ts->bind_host(),
      .port = ts->ysql_port(),
      .dbname = db_name
    }).Connect();
  }

  Result<std::string> PrepareCql(MonoDelta interval = kInterval, MonoDelta retention = kRetention) {
    RETURN_NOT_OK(PrepareCommon());

    auto conn = VERIFY_RESULT(CqlConnect());
    RETURN_NOT_OK(conn.ExecuteQuery(Format(
        "CREATE KEYSPACE IF NOT EXISTS $0", client::kTableName.namespace_name())));

    return CreateSnapshotScheduleAndWaitSnapshot(
        "ycql." + client::kTableName.namespace_name(), interval, retention);
  }

  template <class... Args>
  Result<std::string> CreateSnapshotSchedule(
      MonoDelta interval, MonoDelta retention, Args&&... args) {
    auto out = VERIFY_RESULT(CallJsonAdmin(
        "create_snapshot_schedule", interval.ToMinutes(), retention.ToMinutes(),
        std::forward<Args>(args)...));

    std::string schedule_id{VERIFY_RESULT(GetMemberAsStr(out, "schedule_id"))};
    LOG(INFO) << "Schedule id: " << schedule_id;
    return schedule_id;
  }

  Status DeleteSnapshotSchedule(const std::string& schedule_id) {
    auto out = VERIFY_RESULT(CallJsonAdmin("delete_snapshot_schedule", schedule_id));

    SCHECK_EQ(VERIFY_RESULT(GetMemberAsStr(out, "schedule_id")), schedule_id, IllegalState,
              "Deleted wrong schedule");
    return Status::OK();
  }

  Result<master::SnapshotScheduleOptionsPB> EditSnapshotSchedule(
      const std::string& schedule_id, std::optional<MonoDelta> interval,
      std::optional<MonoDelta> retention) {
    Result<rapidjson::Document> result = STATUS(InvalidArgument, "");
    if (interval && !retention) {
      result =
          CallJsonAdmin("edit_snapshot_schedule", schedule_id, "interval", interval->ToMinutes());
    } else if (!interval && retention) {
      result =
          CallJsonAdmin("edit_snapshot_schedule", schedule_id, "retention", retention->ToMinutes());
    } else if (interval && retention) {
      result = CallJsonAdmin(
          "edit_snapshot_schedule", schedule_id, "interval", interval->ToMinutes(), "retention",
          retention->ToMinutes());
    } else {
      return STATUS(InvalidArgument, "At least one of interval or retention must be set");
    }
    RETURN_NOT_OK(result);
    master::SnapshotScheduleOptionsPB options;
    const auto& schedule = VERIFY_RESULT_REF(GetMember(*result, "schedule"));
    const auto& json_options = VERIFY_RESULT_REF(GetMember(schedule, "options"));
    const auto json_interval = VERIFY_RESULT(GetMemberAsStr(json_options, "interval"));
    options.set_interval_sec(VERIFY_RESULT(MinuteStringToSeconds(json_interval)));
    const auto json_retention = VERIFY_RESULT(GetMemberAsStr(json_options, "retention"));
    options.set_retention_duration_sec(VERIFY_RESULT(MinuteStringToSeconds(json_retention)));
    return options;
  }

  Status WaitForSnapshotsInScheduleCount(
      const std::string& schedule_id, MonoDelta wait_time, uint32_t lower, uint32_t upper,
      const std::string& description) {
    return WaitFor(
        [this, &schedule_id, lower, upper]() -> Result<bool> {
          auto schedule = VERIFY_RESULT(GetSnapshotSchedule(schedule_id));
          const auto snapshots = VERIFY_RESULT(GetMemberAsArray(schedule, "snapshots"));
          return lower <= snapshots.Size() && snapshots.Size() <= upper;
        },
        wait_time * kTimeMultiplier, description);
  }
  // Waits for snapshot count to increase from current to current + delta.
  Status WaitForMoreSnapshots(
      const std::string& schedule_id, MonoDelta wait_time, uint32_t delta,
      const std::string& description) {
    // Get current count.
    auto schedule = VERIFY_RESULT(GetSnapshotSchedule(schedule_id));
    const auto snapshots = VERIFY_RESULT(GetMemberAsArray(schedule, "snapshots"));
    auto current_count = snapshots.Size();
    return WaitFor(
        [this, &schedule_id, delta, current_count]() -> Result<bool> {
          auto schedule = VERIFY_RESULT(GetSnapshotSchedule(schedule_id));
          const auto snapshots = VERIFY_RESULT(GetMemberAsArray(schedule, "snapshots"));
          return current_count + delta <= snapshots.Size();
        },
        wait_time * kTimeMultiplier, description);
  }

  // Note: Only populates interval and retention_duration.
  Result<master::SnapshotScheduleOptionsPB> GetSnapshotScheduleOptions(
      const std::string& schedule_id) {
    auto schedule = VERIFY_RESULT(GetSnapshotSchedule(schedule_id));
    const auto& json_options = VERIFY_RESULT_REF(GetMember(schedule, "options"));

    master::SnapshotScheduleOptionsPB options;
    const auto interval = VERIFY_RESULT(GetMemberAsStr(json_options, "interval"));
    options.set_interval_sec(VERIFY_RESULT(MinuteStringToSeconds(interval)));
    const auto retention = VERIFY_RESULT(GetMemberAsStr(json_options, "retention"));
    options.set_retention_duration_sec(VERIFY_RESULT(MinuteStringToSeconds(retention)));
    return options;
  }

  Status WaitTabletsCleaned(CoarseTimePoint deadline) {
    return Wait([this, deadline]() -> Result<bool> {
      size_t alive_tablets = 0;
      for (size_t i = 0; i != cluster_->num_tablet_servers(); ++i) {
        auto proxy = cluster_->GetTServerProxy<tserver::TabletServerServiceProxy>(i);
        tserver::ListTabletsRequestPB req;
        tserver::ListTabletsResponsePB resp;
        rpc::RpcController controller;
        controller.set_deadline(deadline);
        RETURN_NOT_OK(proxy.ListTablets(req, &resp, &controller));
        for (const auto& tablet : resp.status_and_schema()) {
          if (tablet.tablet_status().table_type() != TableType::TRANSACTION_STATUS_TABLE_TYPE) {
            LOG(INFO) << "Not yet deleted tablet: " << tablet.ShortDebugString();
            ++alive_tablets;
          }
        }
      }
      LOG(INFO) << "Alive tablets: " << alive_tablets;
      return alive_tablets == 0;
    }, deadline, "Deleted tablet cleanup");
  }

  void TestUndeleteTable(bool restart_masters);
  void TestGCHiddenTables();

  void UpdateMiniClusterOptions(ExternalMiniClusterOptions* options) override {
    options->bind_to_unique_loopback_addresses = true;
    options->use_same_ts_ports = true;
    options->num_masters = 3;
  }

  Result<Timestamp> GetCurrentTime() {
    // IMPORTANT NOTE: THE SLEEP IS TEMPORARY AND
    // SHOULD BE REMOVED ONCE GH#12796 IS FIXED.
    SleepFor(MonoDelta::FromSeconds(4 * kTimeMultiplier));
    auto time = Timestamp(VERIFY_RESULT(WallClock()->Now()).time_point);
    LOG(INFO) << "Time to restore: " << time.ToHumanReadableTime();
    return time;
  }

  std::unique_ptr<CppCassandraDriver> cql_driver_;
  std::unique_ptr<TestAdminClient> test_admin_client_;
};

class YbAdminSnapshotScheduleTestWithYsql : public YbAdminSnapshotScheduleTest {
 public:
  void SetUp() override {
    YB_SKIP_TEST_IN_TSAN();
    YbAdminSnapshotScheduleTest::SetUp();
  }
  void UpdateMiniClusterOptions(ExternalMiniClusterOptions* opts) override {
    opts->enable_ysql = true;
    opts->extra_tserver_flags.emplace_back("--ysql_num_shards_per_tserver=1");
    opts->extra_master_flags.emplace_back("--log_ysql_catalog_versions=true");
    opts->extra_master_flags.emplace_back("--consensus_rpc_timeout_ms=5000");
    // Sanitizer masters can stall heartbeats for 10+s (e.g. during clone), expiring short leases.
    opts->extra_master_flags.emplace_back(
        Format("--master_ysql_operation_lease_ttl_ms=$0", 10000 * kTimeMultiplier));
    // Followers applying a sys catalog snapshot op can block UpdateConsensus for 5+s, causing a
    // master failover that aborts in-progress clones.
    opts->extra_master_flags.emplace_back(
        Format("--leader_failure_max_missed_heartbeat_periods=$0", 10 * kTimeMultiplier));
    // Such stalls (up to ~8s) outlast the default 2s raft lease, so the master leader keeps losing
    // its lease and cannot refresh YSQL leases. Must stay below the 15s leader failure timeout.
    if (IsSanitizer()) {
      for (auto flag : {"leader_lease_duration_ms", "ht_lease_duration_ms"}) {
        opts->extra_master_flags.emplace_back(Format("--$0=$1", flag, 4000 * kTimeMultiplier));
      }
    }
    opts->num_masters = 3;
  }

  Status WaitForSelectQueryToMatchExpectation(
      const std::string& query, const std::string& expectation, pgwrapper::PGConn* conn) {
    return LoggedWaitFor([&]() -> Result<bool> {
      auto res = conn->FetchRow<std::string>(query);
      if (!res.ok()) {
        LOG(INFO) << "Fetch row failed. Status: " << res.status();
        return false;
      }
      LOG(INFO) << "Got value: " << *res << ", expected: " << expectation;
      return *res == expectation;
    }, 5s * kTimeMultiplier, "Wait for query to match expectation");
  }

  Status WaitForInsertQueryToSucceed(const std::string& query, pgwrapper::PGConn* conn) {
    return LoggedWaitFor([&]() -> Result<bool> {
      auto res = conn->Execute(query);
      if (res.ok()) {
        return true;
      }
      return false;
    }, 5s * kTimeMultiplier, "Wait for query to match expectation");
  }

  Status WaitForInsertQueryToStopWorking(
      const std::string& insert_query_template, pgwrapper::PGConn* conn, int initial_value) {
    int val = initial_value;
    return LoggedWaitFor([&]() -> Result<bool> {
      std::string insert_query = Format(insert_query_template, val);
      LOG(INFO) << "Executing query: " << insert_query;
      auto res = conn->Execute(insert_query);
      ++val;
      if (!res.ok()) {
        LOG(INFO) << res.ToUserMessage();
        return true;
      }
      return false;
    }, 5s * kTimeMultiplier, "Wait for query to match expectation");
  }

  Status WaitForInsertQueryToMatchExpectation(
      const std::string& insert_template, const std::string& select_template,
      int initial_value, const std::optional<std::string>& expectation, pgwrapper::PGConn* conn) {
    int val = initial_value;
    return LoggedWaitFor(
        [conn, &insert_template, &select_template, &val, &expectation]() -> Result<bool> {
          // First write.
          const auto insert_query = Format(insert_template, val);
          LOG(INFO) << "Executing query: " << insert_query;
          RETURN_NOT_OK(conn->Execute(insert_query));
          // Now read and check if it matches expectation.
          const auto select_query = Format(select_template, val);
          LOG(INFO) << "Executing query: " << select_query;
          auto res = VERIFY_RESULT(conn->FetchRow<std::optional<std::string>>(select_query));
          ++val;
          LOG(INFO) << "Got result: " << AsString(res) << ", expected: " << AsString(expectation);
          return res == expectation;
        },
        5s * kTimeMultiplier, "Wait for query to match expectation");
  }

  void TestPgsqlDropDefault();
  void TestTransactionDuringPITR();
};

class YbAdminSnapshotScheduleTestWithYsqlAndPackedRow : public YbAdminSnapshotScheduleTestWithYsql {
 public:
  void UpdateMiniClusterOptions(ExternalMiniClusterOptions* opts) override {
    YbAdminSnapshotScheduleTestWithYsql::UpdateMiniClusterOptions(opts);
    opts->extra_tserver_flags.emplace_back("--ysql_enable_packed_row=true");
    opts->extra_tserver_flags.emplace_back("--timestamp_history_retention_interval_sec=0");
    opts->extra_tserver_flags.emplace_back("--TEST_delay_create_snapshot_probability=0.25");
    opts->extra_master_flags.emplace_back("--ysql_enable_packed_row=true");
    opts->extra_master_flags.emplace_back("--timestamp_history_retention_interval_sec=0");
  }

  // CREATE TABLE can fail with "Snapshot too old" because of
  // --timestamp_history_retention_interval_sec=0.
  Status CreateTestTable(pgwrapper::PGConn* conn) {
    for (;;) {
      auto status = conn->Execute("CREATE TABLE test_table (key INT PRIMARY KEY, value TEXT)");
      if (status.ok() ||
          status.message().ToBuffer().find("Snapshot too old") == std::string::npos) {
        return status;
      }
    }
  }

  void TestCompactAfterRestoringDroppedColumn(YsqlColocationConfig colocation);
};

TEST_F(YbAdminSnapshotScheduleTest, BadArguments) {
  BuildAndStart();

  ASSERT_NOK(CreateSnapshotSchedule(
      6s, 10min, kTableName.namespace_name(), kTableName.table_name()));
}

TEST_F(YbAdminSnapshotScheduleTest, Basic) {
  BuildAndStart();

  std::string schedule_id = ASSERT_RESULT(CreateSnapshotSchedule(
      6s, 10min, kTableName.namespace_name()));
  std::this_thread::sleep_for(20s);

  Timestamp last_snapshot_time;
  ASSERT_OK(WaitFor([this, schedule_id, &last_snapshot_time]() -> Result<bool> {
    auto schedule = VERIFY_RESULT(GetSnapshotSchedule());
    auto received_schedule_id = VERIFY_RESULT(GetMemberAsStr(schedule, "id"));
    SCHECK_EQ(schedule_id, received_schedule_id, IllegalState, "Wrong schedule id");
    // Check schedule options.
    auto& options = VERIFY_RESULT_REF(GetMember(schedule, "options"));
    const auto filter = VERIFY_RESULT(GetMemberAsStr(options, "filter"));
    SCHECK_EQ(filter, Format("ycql.$0", kTableName.namespace_name()),
              IllegalState, "Wrong filter");
    const auto interval = VERIFY_RESULT(GetMemberAsStr(options, "interval"));
    SCHECK_EQ(interval, "0 min", IllegalState, "Wrong interval");
    const auto retention = VERIFY_RESULT(GetMemberAsStr(options, "retention"));
    SCHECK_EQ(retention, "10 min", IllegalState, "Wrong retention");
    // Check actual snapshots.
    const auto snapshots = VERIFY_RESULT(GetMemberAsArray(schedule, "snapshots"));
    if (snapshots.Size() < 2) {
      return false;
    }
    std::string last_snapshot_time_str;
    for (const auto& snapshot : snapshots) {
      const auto snapshot_time = VERIFY_RESULT(GetMemberAsStr(snapshot, "snapshot_time"));
      if (!last_snapshot_time_str.empty()) {
        const auto previous_snapshot_time = VERIFY_RESULT(
            GetMemberAsStr(snapshot, "previous_snapshot_time"));
        SCHECK_EQ(previous_snapshot_time, last_snapshot_time_str, IllegalState,
                  "Wrong previous_snapshot_hybrid_time");
      }
      last_snapshot_time_str = snapshot_time;
    }
    LOG(INFO) << "Last snapshot time: " << last_snapshot_time_str;
    last_snapshot_time = VERIFY_RESULT(DateTime::TimestampFromString(last_snapshot_time_str));
    return true;
  }, 20s, "At least 2 snapshots"));

  last_snapshot_time.set_value(last_snapshot_time.value() + 1);
  LOG(INFO) << "Restore at: " << last_snapshot_time.ToFormattedString();

  ASSERT_OK(RestoreSnapshotSchedule(schedule_id, last_snapshot_time));
}

// Poll interval set to 10 minutes to prevent early snapshot creation.
class YbAdminSnapshotScheduleTestLongPoll : public YbAdminSnapshotScheduleTest {
 public:
  std::vector<std::string> ExtraMasterFlags() override {
    auto flags = YbAdminSnapshotScheduleTest::ExtraMasterFlags();
    for (auto& f : flags) {
      if (f.rfind("--snapshot_coordinator_poll_interval_ms=", 0) == 0) {
        f = "--snapshot_coordinator_poll_interval_ms=600000";  // 10 minutes
        return flags;
      }
    }
    flags.push_back("--snapshot_coordinator_poll_interval_ms=600000");
    return flags;
  }
};

TEST_F(YbAdminSnapshotScheduleTestLongPoll, FailRestoreWhenNoSnapshotCreated) {
  ASSERT_OK(PrepareCommon());
  auto conn = ASSERT_RESULT(CqlConnect());
  ASSERT_OK(conn.ExecuteQuery(
      Format("CREATE KEYSPACE IF NOT EXISTS $0", client::kTableName.namespace_name())));

  // Create the schedule without waiting for a snapshot to be created.
  auto schedule_id = ASSERT_RESULT(
      CreateSnapshotSchedule(kInterval, kRetention, "ycql." + client::kTableName.namespace_name()));
  auto ns_conn = ASSERT_RESULT(CqlConnect(client::kTableName.namespace_name()));
  ASSERT_OK(ns_conn.ExecuteQuery("CREATE TABLE test_table (key INT PRIMARY KEY, value TEXT)"));

  // Try to restore to current time, which should fail because zero snapshots exist yet.
  Timestamp restore_time(ASSERT_RESULT(WallClock()->Now()).time_point);
  ASSERT_NOK_STR_CONTAINS(
      StartRestoreSnapshotSchedule(schedule_id, restore_time),
      "No snapshots have been created for schedule");
}

TEST_F(YbAdminSnapshotScheduleTest, TestTruncateDisallowedWithPitr) {
  auto schedule_id = ASSERT_RESULT(PrepareCql());
  auto conn = ASSERT_RESULT(CqlConnect(client::kTableName.namespace_name()));
  ASSERT_OK(
      conn.ExecuteQuery("CREATE TABLE test_table (key INT PRIMARY KEY, value TEXT) "
                        "WITH transactions = { 'enabled' : true }"));
  auto s = conn.ExecuteQuery("TRUNCATE TABLE test_table");
  ASSERT_NOK(s);
  ASSERT_STR_CONTAINS(s.ToString(), "Cannot truncate table test_table which has schedule");

  LOG(INFO) << "Enable flag to allow truncate and validate that truncate succeeds";
  ASSERT_OK(cluster_->SetFlagOnMasters("enable_truncate_on_pitr_table", "true"));
  ASSERT_OK(conn.ExecuteQuery("TRUNCATE TABLE test_table"));
}

TEST_F(YbAdminSnapshotScheduleTest, Delete) {
  auto schedule_id = ASSERT_RESULT(PrepareQl(kRetention, kRetention + 1s));

  auto session = client_->NewSession(60s);
  LOG(INFO) << "Create table";
  ASSERT_NO_FATALS(client::kv_table_test::CreateTable(
      client::Transactional::kTrue, 3, client_.get(), &table_));

  LOG(INFO) << "Write values";
  const auto kKeys = Range(100);
  for (auto i : kKeys) {
    ASSERT_OK(client::kv_table_test::WriteRow(&table_, session, i, -i));
  }

  for (auto i : kKeys) {
    ASSERT_OK(client::kv_table_test::DeleteRow(&table_, session, i));
  }

  ASSERT_OK(DeleteSnapshotSchedule(schedule_id));

  ASSERT_OK(WaitFor([this, schedule_id]() -> Result<bool> {
    auto schedule = GetSnapshotSchedule();
    if (!schedule.ok()) {
      if (schedule.status().IsNotFound()) {
        return true;
      }
      return schedule.status();
    }

    const auto& options = VERIFY_RESULT_REF(GetMember(*schedule, "options"));
    auto delete_time = VERIFY_RESULT(GetMemberAsStr(options, "delete_time"));
    LOG(INFO) << "Delete time: " << delete_time;
    return false;
  }, 10s * kTimeMultiplier, "Snapshot schedule cleaned up"));

  ASSERT_OK(WaitFor(
      [this]() -> Result<bool> {
        auto snapshots_json = VERIFY_RESULT(ListSnapshots());
        auto snapshots = snapshots_json.GetArray();
        LOG(INFO) << "Snapshots left: " << snapshots.Size();
        return snapshots.Empty();
      },
      10s * kTimeMultiplier, "Snapshots cleaned up"));

  ASSERT_OK(WaitFor([this]() -> Result<bool> {
    for (auto* tserver : cluster_->tserver_daemons()) {
      auto proxy = cluster_->GetProxy<tserver::TabletServerAdminServiceProxy>(tserver);
      tserver::FlushTabletsRequestPB req;
      req.set_dest_uuid(tserver->uuid());
      req.set_all_tablets(true);
      tserver::FlushTabletsResponsePB resp;
      rpc::RpcController controller;
      controller.set_timeout(30s);
      RETURN_NOT_OK(proxy.FlushTablets(req, &resp, &controller));

      req.set_operation(tserver::FlushTabletsRequestPB::COMPACT);
      controller.Reset();
      RETURN_NOT_OK(proxy.FlushTablets(req, &resp, &controller));
    }

    for (auto* tserver : cluster_->tserver_daemons()) {
      auto proxy = cluster_->GetProxy<tserver::TabletServerServiceProxy>(tserver);
      tserver::ListTabletsRequestPB req;
      tserver::ListTabletsResponsePB resp;

      rpc::RpcController controller;
      controller.set_timeout(30s);

      RETURN_NOT_OK(proxy.ListTablets(req, &resp, &controller));

      for (const auto& tablet : resp.status_and_schema()) {
        if (tablet.tablet_status().table_type() == TableType::TRANSACTION_STATUS_TABLE_TYPE) {
          continue;
        }
        if (tablet.tablet_status().sst_files_disk_size() != 0) {
          LOG(INFO) << "Tablet status: " << tablet.tablet_status().ShortDebugString();
          return false;
        }
      }
    }
    return true;
  }, 1s * kHistoryRetentionIntervalSec * kTimeMultiplier, "Compact SST files"));
}

// Modifies the interval of a snapshot schedule and uses the number of snapshots in the schedule as
// proxy to verify the update was successfully applied.
TEST_F(YbAdminSnapshotScheduleTest, EditInterval) {
  auto schedule_id = ASSERT_RESULT(PrepareQl(10s, 60s));
  // For a schedule with interval 10s and retention 60s, we expect 6 snapshots to be live
  // in the schedule in the steady state.
  ASSERT_OK(WaitForSnapshotsInScheduleCount(
      schedule_id, 5min, 5, 7, "Waiting for initial steady state snapshots"));
  LOG(INFO) << "Edit snapshot schedule.";
  // We don't check the return value because values are rounded down to nearest minute.
  ASSERT_RESULT(EditSnapshotSchedule(schedule_id, 20s, {}));
  // For a schedule with interval 20s and retention 60s, we expect 3 snapshots to be live in the
  // schedule in the steady state.
  ASSERT_OK(WaitForSnapshotsInScheduleCount(
      schedule_id, 5min, 2, 4, "Waiting for edited steady state snapshots"));
}

// Modifies the retention of a snapshot schedule and uses the number of snapshots in the schedule as
// a proxy to verify the update was successfully applied.
TEST_F(YbAdminSnapshotScheduleTest, EditRetention) {
  auto schedule_id = ASSERT_RESULT(PrepareQl(10s, 60s));
  // For a schedule with interval 10s and retention 60s, we expect 6 snapshots to be live
  // in the schedule in the steady state.
  ASSERT_OK(WaitForSnapshotsInScheduleCount(
      schedule_id, 5min, 5, 7, "Waiting for initial steady state snapshots"));
  LOG(INFO) << "Edit snapshot schedule.";
  // We don't check the return value because values are rounded down to nearest minute.
  ASSERT_RESULT(EditSnapshotSchedule(schedule_id, {}, 30s));
  // For a schedule with interval 10s and retention 30s, we expect 3 snapshots to be live in the
  // schedule in the steady state.
  ASSERT_OK(WaitForSnapshotsInScheduleCount(
      schedule_id, 5min, 2, 4, "Waiting for edited steady state snapshots"));
}

// Modifies the interval and retention of a snapshot schedule and uses the number of snapshots in
// the schedule as a proxy to verify the update was successfully applied.
TEST_F(YbAdminSnapshotScheduleTest, EditIntervalAndRetention) {
  auto schedule_id = ASSERT_RESULT(PrepareQl(10s, 60s));
  // For a schedule with interval 10s and retention 90s, we expect 6 snapshots to be live
  // in the schedule in the steady state.
  ASSERT_OK(WaitForSnapshotsInScheduleCount(
      schedule_id, 5min, 5, 7, "Waiting for initial steady state snapshots"));
  LOG(INFO) << "Edit snapshot schedule.";
  // We don't check the return value because values are rounded down to nearest minute.
  ASSERT_RESULT(EditSnapshotSchedule(schedule_id, 15s, 30s));
  // For a schedule with interval 15s and retention 30s, we expect 2 snapshots to be live in the
  // schedule in the steady state.
  ASSERT_OK(WaitForSnapshotsInScheduleCount(
      schedule_id, 5min, 1, 3, "Waiting for edited steady state snapshots"));
}

TEST_F(YbAdminSnapshotScheduleTest, EditSnapshotScheduleCheckOptions) {
  auto schedule_id = ASSERT_RESULT(PrepareQl(1min, 10min));
  LOG(INFO) << "Edit snapshot schedule.";
  auto edit_options = ASSERT_RESULT(EditSnapshotSchedule(schedule_id, 2min, 8min));
  ASSERT_EQ(edit_options.interval_sec(), 60 * 2);
  ASSERT_EQ(edit_options.retention_duration_sec(), 60 * 8);
  LOG(INFO) << "Sanity check returned value against list_snapshot_schedule.";
  auto list_options = ASSERT_RESULT(GetSnapshotScheduleOptions(schedule_id));
  ASSERT_EQ(list_options.interval_sec(), 60 * 2);
  ASSERT_EQ(list_options.retention_duration_sec(), 60 * 8);
}

TEST_F(YbAdminSnapshotScheduleTest, EditIntervalZero) {
  auto schedule_id = ASSERT_RESULT(PrepareQl(1min, 10min));
  auto result = EditSnapshotSchedule(schedule_id, 0min, {});
  ASSERT_NOK(result);
  ASSERT_STR_CONTAINS(result.status().ToString(), "Zero interval");
}

TEST_F(YbAdminSnapshotScheduleTest, EditRetentionZero) {
  auto schedule_id = ASSERT_RESULT(PrepareQl(1min, 10min));
  auto result = EditSnapshotSchedule(schedule_id, {}, 0min);
  ASSERT_NOK(result);
  ASSERT_STR_CONTAINS(result.status().ToString(), "Zero retention");
}

TEST_F(YbAdminSnapshotScheduleTest, EditRepeatedInterval) {
  auto schedule_id = ASSERT_RESULT(PrepareQl(1min, 10min));
  auto result =
      CallJsonAdmin("edit_snapshot_schedule", schedule_id, "interval", "1", "interval", "2");
  ASSERT_NOK(result);
  ASSERT_STR_CONTAINS(result.status().ToString(), "Repeated interval");
}

TEST_F(YbAdminSnapshotScheduleTest, EditRepeatedRetention) {
  auto schedule_id = ASSERT_RESULT(PrepareQl(1min, 10min));
  auto result =
      CallJsonAdmin("edit_snapshot_schedule", schedule_id, "retention", "1", "retention", "2");
  ASSERT_NOK(result);
  ASSERT_STR_CONTAINS(result.status().ToString(), "Repeated retention");
}

TEST_F(YbAdminSnapshotScheduleTest, EditIntervalLargerThanRetention) {
  auto schedule_id = ASSERT_RESULT(PrepareQl(2min, 5min));
  auto result = EditSnapshotSchedule(schedule_id, {}, 1min);
  ASSERT_NOK(result);
  ASSERT_STR_CONTAINS(result.status().ToString(), "Interval must be strictly less than retention");
}

TEST_F(YbAdminSnapshotScheduleTest, CloneYcql) {
  ASSERT_RESULT(PrepareCql());
  const auto kSourceNamespace = "ycql." + client::kTableName.namespace_name();
  auto session = client_->NewSession(60s);
  constexpr int rows_per_iter = 5;

  LOG(INFO) << "Create table";
  ASSERT_NO_FATALS(client::kv_table_test::CreateTable(
      client::Transactional::kTrue, 3, client_.get(), &table_));

  auto write_rows = [&](int* offset, int num_rows) -> Status {
    int end_row = *offset + num_rows;
    for (; *offset < end_row; ++(*offset)) {
      RETURN_NOT_OK(client::kv_table_test::WriteRow(&table_, session, *offset, -(*offset)));
    }
    return Status::OK();
  };

  LOG(INFO) << "Write first set of rows";
  int cur_row = 1;
  ASSERT_OK(write_rows(&cur_row, rows_per_iter));
  // Create a window to restore in (we can only restore with 1s granularity).
  SleepFor(3s);
  Timestamp restore_time(ASSERT_RESULT(WallClock()->Now()).time_point);
  SleepFor(3s);
  LOG(INFO) << "Write second set of rows";
  ASSERT_OK(write_rows(&cur_row, rows_per_iter));

  auto source_rows = ASSERT_RESULT(client::kv_table_test::SelectAllRows(&table_, session));
  ASSERT_EQ(source_rows.size(), 2 * rows_per_iter);

  auto open_target_table = [&](const std::string& target_namespace_name)
      -> Result<client::TableHandle> {
    client::YBTableName target_table_name(
        YQL_DATABASE_CQL, target_namespace_name, table_.name().table_name());
    client::TableHandle target_table;

    RETURN_NOT_OK(target_table.Open(target_table_name, client_.get()));
    return target_table;
  };

  // Absolute timestamp format. Should have the first set of rows.
  auto target_namespace_name = "absolute_time_namespace";
  ASSERT_OK(cluster_->SetFlagOnMasters("enable_db_clone", "true"));
  ASSERT_OK(CloneAndWait(
      kSourceNamespace, target_namespace_name, 30s /* timeout */,
      restore_time.ToFormattedString()));
  auto target_table = ASSERT_RESULT(open_target_table(target_namespace_name));
  auto target_rows = ASSERT_RESULT(client::kv_table_test::SelectAllRows(&target_table, session));
  ASSERT_EQ(target_rows.size(), rows_per_iter);

  // Minus interval format. Should have the first set of rows.
  auto secs = (ASSERT_RESULT(WallClock()->Now()).time_point - restore_time.ToInt64()) / 1000000;
  target_namespace_name = "minus_interval_namespace";
  ASSERT_OK(CloneAndWait(
      kSourceNamespace, target_namespace_name, 30s /* timeout */, "minus", Format("$0s", secs)));
  target_table = ASSERT_RESULT(open_target_table(target_namespace_name));
  target_rows = ASSERT_RESULT(client::kv_table_test::SelectAllRows(&target_table, session));
  ASSERT_EQ(target_rows.size(), rows_per_iter);

  // No timestamp format (clone as of now). Should have both sets of rows.
  target_namespace_name = "no_timestamp_namespace";
  ASSERT_OK(CloneAndWait(kSourceNamespace, target_namespace_name, 30s /* timeout */));
  target_table = ASSERT_RESULT(open_target_table(target_namespace_name));
  target_rows = ASSERT_RESULT(client::kv_table_test::SelectAllRows(&target_table, session));
  ASSERT_EQ(target_rows.size(), 2 * rows_per_iter);
}

TEST_F(YbAdminSnapshotScheduleTest, DeleteRowsFromCloneYcql) {
  ASSERT_RESULT(PrepareCql());
  const auto kSourceNamespace = "ycql." + client::kTableName.namespace_name();
  const auto kTableName = "test_table";

  auto conn = ASSERT_RESULT(CqlConnect(client::kTableName.namespace_name()));
  ASSERT_OK(conn.ExecuteQueryFormat(
      "CREATE TABLE $0(key INT PRIMARY KEY, value INT) WITH TRANSACTIONS = {'enabled' : true};",
      kTableName));
  ASSERT_OK(conn.ExecuteQueryFormat(
      "CREATE INDEX idx ON $0(value) WITH TRANSACTIONS = {'enabled' : true};",
      kTableName));
  ASSERT_OK(conn.ExecuteQueryFormat("INSERT INTO $0(key, value) VALUES (1, 2)", kTableName));

  // Create a window to restore in (we can only restore with 1s granularity).
  SleepFor(3s);
  Timestamp restore_time(ASSERT_RESULT(WallClock()->Now()).time_point);
  SleepFor(3s);

  ASSERT_OK(conn.ExecuteQueryFormat("DELETE FROM $0 WHERE key=1", kTableName));

  const auto kTargetNamespace = "cloned";
  ASSERT_OK(cluster_->SetFlagOnMasters("enable_db_clone", "true"));
  ASSERT_OK(CloneAndWait(
      kSourceNamespace, kTargetNamespace, 30s /* timeout */,
      restore_time.ToFormattedString()));

  auto target_conn = ASSERT_RESULT(CqlConnect(kTargetNamespace));
  auto row_count = ASSERT_RESULT(target_conn.ExecuteWithResult(
      Format("SELECT COUNT(*) FROM $0", kTableName)));
  ASSERT_EQ(row_count.RenderToString(), "1");
  ASSERT_OK(target_conn.ExecuteQueryFormat("DELETE FROM $0 WHERE key=1", kTableName));
  row_count = ASSERT_RESULT(target_conn.ExecuteWithResult(
      Format("SELECT COUNT(*) FROM $0", kTableName)));
  ASSERT_EQ(row_count.RenderToString(), "0");
}

// A ysql clone sends a ClearMetacache RPC to every tserver and enables connections to the target
// database once they have all answered. The per-tserver callbacks run concurrently, so electing
// the one that runs EnableDbConnections has to be atomic: a second EnableDbConnections task runs
// ALTER DATABASE against the same pg_database row, both DDLs hold kHighestPriority, and neither
// can win the conflict, so the clone is aborted instead of retried.
TEST_F_EX(
    YbAdminSnapshotScheduleTest, CloneConcurrentClearMetacacheCallbacks,
    YbAdminSnapshotScheduleTestWithYsql) {
  const std::string kSourceDb = "source_database";
  const std::string kTargetDb = "cloned_database";

  ASSERT_OK(PrepareCloneSource(kSourceDb));
  // Hold every callback after it has recorded its tserver, so that they all reach the election
  // together. Without this the callbacks are far enough apart that only the last one sees a zero
  // count, which is why the race only shows up on loaded (sanitizer) CI hosts.
  ASSERT_OK(cluster_->SetFlagOnMasters("TEST_delay_after_clearing_tserver_metacache_ms", "3000"));

  ASSERT_OK(CloneAndWait("ysql." + kSourceDb, kTargetDb, 2min /* timeout */));

  auto target_conn = ASSERT_RESULT(PgConnect(kTargetDb));
  ASSERT_EQ(
      ASSERT_RESULT(target_conn.FetchRow<int64_t>("SELECT COUNT(*) FROM test_table")), 1);
}

// A tserver that did not clear its metacache may still route to the source namespace's tablets, so
// a clone that cannot confirm every tserver has to abort rather than enable connections. Before
// the ClearMetacache callback carried a status, the failure counted as a successful clear and the
// clone completed.
TEST_F_EX(
    YbAdminSnapshotScheduleTest, CloneAbortsWhenClearMetacacheFails,
    YbAdminSnapshotScheduleTestWithYsql) {
  const std::string kSourceDb = "source_database";
  const std::string kTargetDb = "cloned_database";

  ASSERT_OK(PrepareCloneSource(kSourceDb));
  // One tserver is enough: the clone must abort even though the others cleared successfully.
  ASSERT_OK(cluster_->SetFlag(
      cluster_->tablet_server(0), "TEST_fail_clear_metacache", "true"));

  auto status = CloneAndWait("ysql." + kSourceDb, kTargetDb, 2min /* timeout */);
  ASSERT_NOK(status);
  ASSERT_TRUE(status.IsAborted()) << status;
  ASSERT_STR_CONTAINS(status.ToString(), "Failing ClearMetacache for test");
}

// The EnableDbConns callback runs from the task's Finished hook, so it reports the failure and
// aborts.
TEST_F_EX(
    YbAdminSnapshotScheduleTest, CloneAbortsWhenEnableDbConnsFails,
    YbAdminSnapshotScheduleTestWithYsql) {
  const std::string kSourceDb = "source_database";
  const std::string kTargetDb = "cloned_database";

  ASSERT_OK(PrepareCloneSource(kSourceDb));
  // The master picks the tserver for this task itself, so every one of them has to fail.
  ASSERT_OK(cluster_->SetFlagOnTServers("TEST_fail_enable_db_conns", "true"));

  auto status = CloneAndWait("ysql." + kSourceDb, kTargetDb, 2min /* timeout */);
  ASSERT_NOK(status);
  ASSERT_TRUE(status.IsAborted()) << status;
  ASSERT_STR_CONTAINS(status.ToString(), "Failing EnableDbConns for test");
}

TEST_F(YbAdminSnapshotScheduleTest, CreateIntervalZero) {
  ASSERT_OK(PrepareCommon());
  ASSERT_OK(client_->CreateNamespaceIfNotExists(
      client::kTableName.namespace_name(), client::kTableName.namespace_type()));
  auto result = CreateYcqlSnapshotSchedule(client::kTableName.namespace_name(), 0min, kRetention);
  ASSERT_NOK(result);
  ASSERT_STR_CONTAINS(result.status().ToString(), "Zero interval");
}

TEST_F(YbAdminSnapshotScheduleTest, CreateRetentionZero) {
  ASSERT_OK(PrepareCommon());
  ASSERT_OK(client_->CreateNamespaceIfNotExists(
      client::kTableName.namespace_name(), client::kTableName.namespace_type()));
  auto result = CreateYcqlSnapshotSchedule(client::kTableName.namespace_name(), kInterval, 0min);
  ASSERT_NOK(result);
  ASSERT_STR_CONTAINS(result.status().ToString(), "Zero retention");
}

TEST_F(YbAdminSnapshotScheduleTest, CreateIntervalLargerThanRetention) {
  ASSERT_OK(PrepareCommon());
  ASSERT_OK(client_->CreateNamespaceIfNotExists(
      client::kTableName.namespace_name(), client::kTableName.namespace_type()));
  auto result = CreateYcqlSnapshotSchedule(client::kTableName.namespace_name(), 2min, 1min);
  ASSERT_NOK(result);
  ASSERT_STR_CONTAINS(result.status().ToString(), "Interval must be strictly less than retention");
}

void YbAdminSnapshotScheduleTest::TestUndeleteTable(bool restart_masters) {
  auto schedule_id = ASSERT_RESULT(PrepareQl());

  auto session = client_->NewSession(60s);
  LOG(INFO) << "Create table";
  ASSERT_NO_FATALS(client::kv_table_test::CreateTable(
      client::Transactional::kTrue, 3, client_.get(), &table_));

  LOG(INFO) << "Write values";
  constexpr int kMinKey = 1;
  constexpr int kMaxKey = 100;
  for (int i = kMinKey; i <= kMaxKey; ++i) {
    ASSERT_OK(client::kv_table_test::WriteRow(&table_, session, i, -i));
  }

  Timestamp time(ASSERT_RESULT(WallClock()->Now()).time_point);

  LOG(INFO) << "Delete table";
  ASSERT_OK(client_->DeleteTable(client::kTableName));

  ASSERT_NOK(client::kv_table_test::WriteRow(&table_, session, kMinKey, 0));

  ASSERT_NO_FATALS(client::kv_table_test::CreateTable(
      client::Transactional::kTrue, 3, client_.get(), &table_));

  ASSERT_OK(client::kv_table_test::WriteRow(&table_, session, kMinKey, 0));

  if (restart_masters) {
    ASSERT_OK(RestartAllMasters(cluster_.get()));
  }

  LOG(INFO) << "Restore schedule";
  ASSERT_OK(RestoreSnapshotSchedule(schedule_id, time));

  ASSERT_OK(table_.Open(client::kTableName, client_.get()));

  LOG(INFO) << "Reading rows";
  auto rows = ASSERT_RESULT(client::kv_table_test::SelectAllRows(&table_, session));
  LOG(INFO) << "Rows: " << AsString(rows);
  ASSERT_EQ(rows.size(), kMaxKey - kMinKey + 1);
  for (int i = kMinKey; i <= kMaxKey; ++i) {
    ASSERT_EQ(rows[i], -i);
  }

  constexpr int kExtraKey = kMaxKey + 1;
  ASSERT_OK(client::kv_table_test::WriteRow(&table_, session, kExtraKey, -kExtraKey));
  auto extra_value = ASSERT_RESULT(client::kv_table_test::SelectRow(&table_, session, kExtraKey));
  ASSERT_EQ(extra_value, -kExtraKey);
}

TEST_F(YbAdminSnapshotScheduleTest, UndeleteTable) {
  TestUndeleteTable(false);
}

TEST_F(YbAdminSnapshotScheduleTest, UndeleteTableWithRestart) {
  TestUndeleteTable(true);
}

TEST_F(YbAdminSnapshotScheduleTest, CleanupDeletedTablets) {
  auto schedule_id = ASSERT_RESULT(PrepareQl(kInterval, kInterval + 1s));

  auto session = client_->NewSession(60s);
  LOG(INFO) << "Create table";
  ASSERT_NO_FATALS(client::kv_table_test::CreateTable(
      client::Transactional::kTrue, 3, client_.get(), &table_));

  LOG(INFO) << "Write values";
  constexpr int kMinKey = 1;
  constexpr int kMaxKey = 100;
  for (int i = kMinKey; i <= kMaxKey; ++i) {
    ASSERT_OK(client::kv_table_test::WriteRow(&table_, session, i, -i));
  }

  LOG(INFO) << "Delete table";
  ASSERT_OK(client_->DeleteTable(client::kTableName));

  auto deadline = CoarseMonoClock::now() + kInterval + 10s;

  // Wait tablets deleted from tservers.
  ASSERT_OK(WaitTabletsCleaned(deadline));

  // Wait table marked as deleted.
  ASSERT_OK(Wait([this, deadline]() -> Result<bool> {
    auto proxy = cluster_->GetLeaderMasterProxy<master::MasterDdlProxy>();
    master::ListTablesRequestPB req;
    master::ListTablesResponsePB resp;
    rpc::RpcController controller;
    controller.set_deadline(deadline);
    req.set_include_not_running(true);
    RETURN_NOT_OK(proxy.ListTables(req, &resp, &controller));
    for (const auto& table : resp.tables()) {
      if (table.table_type() != TableType::TRANSACTION_STATUS_TABLE_TYPE
          && table.relation_type() != master::RelationType::SYSTEM_TABLE_RELATION
          && table.state() != master::SysTablesEntryPB::DELETED) {
        LOG(INFO) << "Not yet deleted table: " << table.ShortDebugString();
        return false;
      }
    }
    return true;
  }, deadline, "Deleted table cleanup"));
}

// Masters whose followers can be made to answer the leader later than the leader lease lasts. The
// leader then commits and applies operations while it has no valid lease, and stays the leader.
class YbAdminSnapshotScheduleTestWithYsqlSlowMasterFollowers
    : public YbAdminSnapshotScheduleTestWithYsql {
 public:
  static constexpr int kLeaseMs = 5000 * kTimeMultiplier;
  static constexpr int kFollowerDelayMs = 8000 * kTimeMultiplier;

  void UpdateMiniClusterOptions(ExternalMiniClusterOptions* opts) override {
    YbAdminSnapshotScheduleTestWithYsql::UpdateMiniClusterOptions(opts);
    for (auto flag : {"leader_lease_duration_ms", "ht_lease_duration_ms"}) {
      opts->extra_master_flags.emplace_back(Format("--$0=$1", flag, kLeaseMs));
    }
    // A delayed answer must not look like a failed RPC to the leader, or like a failed leader to
    // the followers.
    opts->extra_master_flags.emplace_back(
        Format("--consensus_rpc_timeout_ms=$0", 4 * kFollowerDelayMs));
    opts->extra_master_flags.emplace_back(
        Format("--leader_failure_max_missed_heartbeat_periods=$0", 4 * kFollowerDelayMs / 500));
    // The leader reloads the sys catalog once it has a lease again, and gives up after this long.
    opts->extra_master_flags.emplace_back(
        Format("--master_failover_catchup_timeout_ms=$0", 8 * kFollowerDelayMs));
    // The leader cannot refresh the YSQL leases of the tservers while it has no lease.
    opts->extra_master_flags.emplace_back(
        Format("--master_ysql_operation_lease_ttl_ms=$0", 8 * kFollowerDelayMs));
  }

  Status SetFollowerMastersDelay(size_t leader_idx, int delay_ms) {
    for (size_t i = 0; i != cluster_->num_masters(); ++i) {
      if (i != leader_idx) {
        RETURN_NOT_OK(cluster_->SetFlag(
            cluster_->master(i), "TEST_delay_update_consensus_requests_ms",
            std::to_string(delay_ms)));
      }
    }
    return Status::OK();
  }
};

// The master leader can commit the sys catalog restore of a PITR while it has no valid leader
// lease, for example when the other masters were unreachable for a while. It is still the leader,
// so it has to finish the restore: nobody else will until the next master leader change.
TEST_F_EX(YbAdminSnapshotScheduleTest, PgsqlRestoreCommittedWithoutLeaderLease,
          YbAdminSnapshotScheduleTestWithYsqlSlowMasterFollowers) {
  auto schedule_id = ASSERT_RESULT(PreparePg());
  auto conn = ASSERT_RESULT(PgConnect(client::kTableName.namespace_name()));
  ASSERT_OK(conn.Execute("CREATE TABLE test_table (key INT PRIMARY KEY, value TEXT)"));
  ASSERT_OK(conn.Execute("INSERT INTO test_table VALUES (1, 'before')"));
  auto time = ASSERT_RESULT(GetCurrentTime());
  ASSERT_OK(conn.Execute("INSERT INTO test_table VALUES (2, 'after')"));
  // The restore needs a snapshot that is newer than the restore time. Have one ready, because the
  // leader cannot create it once it has no lease.
  ASSERT_OK(WaitNewCompleteSnapshot(schedule_id));

  auto leader_idx = ASSERT_RESULT(cluster_->GetLeaderMasterIndex());
  ASSERT_OK(SetFollowerMastersDelay(leader_idx, kFollowerDelayMs));
  // The leader accepts the request while its lease is still valid. The followers acknowledge the
  // restore operation after that lease has expired, so the leader applies it without a lease.
  auto restoration_id = ASSERT_RESULT(StartRestoreSnapshotSchedule(schedule_id, time));
  ASSERT_OK(SetFollowerMastersDelay(leader_idx, 0));

  ASSERT_OK(WaitRestorationDone(restoration_id, 60s * kTimeMultiplier));
  ASSERT_EQ(leader_idx, ASSERT_RESULT(cluster_->GetLeaderMasterIndex()));

  conn = ASSERT_RESULT(PgConnect(client::kTableName.namespace_name()));
  ASSERT_OK(WaitForSelectQueryToMatchExpectation(
      "SELECT string_agg(value, ',' ORDER BY key) FROM test_table", "before", &conn));
}

TEST_F(YbAdminSnapshotScheduleTest, ListRestorationsAfterFailover) {
  auto schedule_id = ASSERT_RESULT(PrepareQl(2s * kTimeMultiplier, 10s * kTimeMultiplier));

  Timestamp time(ASSERT_RESULT(WallClock()->Now()).time_point);

  // Create a table.
  LOG(INFO) << "Create table";
  ASSERT_NO_FATALS(client::kv_table_test::CreateTable(
      client::Transactional::kTrue, 3, client_.get(), &table_));

  SleepFor(MonoDelta::FromSeconds(6 * kTimeMultiplier));

  // Restore to the time noted above.
  ASSERT_OK(RestoreSnapshotSchedule(schedule_id, time));

  // Perform a master leader stepdown.
  LOG(INFO) << "Stepping down the master leader";
  ASSERT_OK(cluster_->StepDownMasterLeaderAndWaitForNewLeader());

  // list_snapshot_restorations should not fatal now.
  auto restorations = ASSERT_RESULT(GetAllRestorationIds());
  ASSERT_EQ(restorations.size(), 1);
  LOG(INFO) << "Restoration: " << restorations[0];
}

// Scheduled snapshot creation must resume on a master that started a snapshot, lost
// leadership before it finished, and later became leader again.
TEST_F(YbAdminSnapshotScheduleTest, CreatingSnapshotMarkerHealedAfterFailover) {
  auto schedule_id = ASSERT_RESULT(PrepareQl());

  LOG(INFO) << "Create table";
  ASSERT_NO_FATALS(client::kv_table_test::CreateTable(
      client::Transactional::kTrue, 8, client_.get(), &table_));

  const auto original_leader_uuid = cluster_->GetLeaderMaster()->uuid();

  // Stall tablet snapshot creation so the leader is mid-create when it steps down.
  ASSERT_OK(cluster_->SetFlagOnTServers("TEST_pause_create_checkpoint", "true"));
  auto snapshot_state = [this](const std::string& id) -> Result<std::string> {
    auto snapshots = VERIFY_RESULT(ListSnapshots());
    for (const auto& snapshot : snapshots.GetArray()) {
      if (VERIFY_RESULT(GetMemberAsStr(snapshot, "id")) == id) {
        return std::string(VERIFY_RESULT(GetMemberAsStr(snapshot, "state")));
      }
    }
    return std::string();
  };
  // A create that started before the pause flag landed can slip past the pause point and
  // complete normally; wait for one that stays CREATING.
  std::string stuck_snapshot_id;
  ASSERT_OK(WaitFor([this, &snapshot_state, &stuck_snapshot_id]() -> Result<bool> {
    auto snapshots = VERIFY_RESULT(ListSnapshots());
    std::string candidate;
    for (const auto& snapshot : snapshots.GetArray()) {
      if (VERIFY_RESULT(GetMemberAsStr(snapshot, "state")) == "CREATING") {
        candidate = VERIFY_RESULT(GetMemberAsStr(snapshot, "id"));
        break;
      }
    }
    if (candidate.empty()) {
      return false;
    }
    SleepFor(MonoDelta::FromSeconds(1 * kTimeMultiplier));
    if (VERIFY_RESULT(snapshot_state(candidate)) != "CREATING") {
      return false;
    }
    stuck_snapshot_id = candidate;
    return true;
  }, kInterval * 5, "Wait for a snapshot stuck in CREATING"));

  LOG(INFO) << "Stepping down master leader " << original_leader_uuid
            << ", stuck snapshot " << stuck_snapshot_id;
  ASSERT_OK(cluster_->StepDownMasterLeaderAndWaitForNewLeader());
  // The paused snapshot must still be mid-create; otherwise the marker was cleared normally
  // and the leak was not reproduced.
  ASSERT_EQ(ASSERT_RESULT(snapshot_state(stuck_snapshot_id)), "CREATING");
  ASSERT_OK(cluster_->SetFlagOnTServers("TEST_pause_create_checkpoint", "false"));

  // The new leader finishes the stuck snapshot and keeps the schedule going.
  ASSERT_OK(WaitNewSnapshot(schedule_id));

  LOG(INFO) << "Returning leadership to " << original_leader_uuid;
  ASSERT_OK(WaitFor([this, &original_leader_uuid]() -> Result<bool> {
    if (cluster_->GetLeaderMaster()->uuid() == original_leader_uuid) {
      return true;
    }
    RETURN_NOT_OK(cluster_->StepDownMasterLeaderAndWaitForNewLeader(original_leader_uuid));
    return cluster_->GetLeaderMaster()->uuid() == original_leader_uuid;
  }, 60s * kTimeMultiplier, "Wait for original master to regain leadership"));

  // Fails without the marker heal: the re-elected leader never creates snapshots again.
  ASSERT_OK(WaitNewSnapshot(schedule_id));

  ASSERT_OK(RestoreSnapshotSchedule(schedule_id, ASSERT_RESULT(GetCurrentTime())));
}

TEST_F(YbAdminSnapshotScheduleTest, ListRestorationsTestMigration) {
  auto schedule_id = ASSERT_RESULT(PrepareQl(2s * kTimeMultiplier, 10s * kTimeMultiplier));

  Timestamp time(ASSERT_RESULT(WallClock()->Now()).time_point);

  // Create a table.
  LOG(INFO) << "Create table";
  ASSERT_NO_FATALS(client::kv_table_test::CreateTable(
      client::Transactional::kTrue, 3, client_.get(), &table_));

  SleepFor(MonoDelta::FromSeconds(6 * kTimeMultiplier));

  // Simulate old behavior.
  ASSERT_OK(cluster_->SetFlagOnMasters("TEST_update_aggregated_restore_state", "true"));

  // Restore to the time noted above.
  ASSERT_OK(RestoreSnapshotSchedule(schedule_id, time));

  // Reload this data.
  cluster_->Shutdown();
  ASSERT_OK(cluster_->Restart());
  LOG(INFO) << "Restarted cluster";

  // list_snapshot_restorations should not fatal now.
  auto restorations = ASSERT_RESULT(GetAllRestorationIds());
  ASSERT_EQ(restorations.size(), 1);
  LOG(INFO) << "Restoration: " << restorations[0];
}

YB_DEFINE_ENUM(RestoreType, (kPITR)(kClone));
using ScheduleRestoreTestParams = std::tuple<YsqlColocationConfig, RestoreType>;

// This class simplifies the way to run PITR and DB clone tests against colocated & non-colocated
// databases. After setting the callback functions, calling RunTestWithColocatedParam performs the
// test.
// This class should not be instantiated directly. Instead, use the classes that specify
// which combinations to run.
class YbAdminSnapshotScheduleTestWithYsqlParam
    : public YbAdminSnapshotScheduleTestWithYsql,
      public ::testing::WithParamInterface<ScheduleRestoreTestParams> {
 public:
  void SetUp() override {
    YbAdminSnapshotScheduleTestWithYsql::SetUp();
  }

  using StepCallback = std::function<void(const std::string&, const std::string&)>;

  void UpdateMiniClusterOptions(ExternalMiniClusterOptions* opts) override {
    YbAdminSnapshotScheduleTestWithYsql::UpdateMiniClusterOptions(opts);
    opts->extra_tserver_flags.emplace_back("--ysql_beta_feature_tablegroup=true");
    // None of the parameterized PITR/clone tests exercise master failover or follower-side sys
    // catalog restore. The fixtures that do (YbAdminSnapshotScheduleFailoverTests,
    // YbAdminSnapshotConsistentRestoreFailoverTest and the other non-parameterized ones) keep the
    // num_masters = 3 set by YbAdminSnapshotScheduleTest. A single master roughly halves the
    // per-case cost of cluster start, CREATE DATABASE and restore.
    opts->num_masters = 1;
  }

  virtual std::vector<std::string> ExtraTSFlags() override {
    auto flags = YbAdminSnapshotScheduleTestWithYsql::ExtraTSFlags();
    flags.push_back("--ysql_hba_conf_csv=local all yugabyte trust, host all all all trust");
    // Needed to eliminate the role of sequence cache when creating new connections to the DB
    flags.push_back("--ysql_sequence_cache_minval=1");
    return flags;
  }

  virtual std::vector<std::string> ExtraMasterFlags() override {
    auto flags = YbAdminSnapshotScheduleTestWithYsql::ExtraMasterFlags();
    flags.push_back("--enable_db_clone=true");
    return flags;
  }

  YsqlColocationConfig GetColocationParam() { return std::get<0>(GetParam()); }
  RestoreType GetRestoreType() { return std::get<1>(GetParam()); }

  Result<std::string> PreparePgWithColocatedParam() { return PreparePg(GetColocationParam()); }

  std::string GetRestoredDbName() {
    return GetRestoreType() == RestoreType::kClone ?
           "clone_target_db" :
           kTableName.namespace_name();
  }

  Result<pgwrapper::PGConn> ConnectToRestoredDb() {
    return PgConnect(GetRestoredDbName());
  }

  Status RestoreSnapshotSchedule(
      const std::string& schedule_id, Timestamp restore_at) override {
    if (GetRestoreType() != RestoreType::kClone) {
      return YbAdminSnapshotScheduleTest::RestoreSnapshotSchedule(schedule_id, restore_at);
    }
    return CloneAndWait(
        "ysql." + kTableName.namespace_name(), GetRestoredDbName(), 2min /* timeout */,
        restore_at.ToFormattedString());
  }

  void ExecuteOnTables(std::string non_colo_prefix,
                       std::string non_colo_option,
                       std::vector<std::string> colo_prefixes,
                       std::string colo_option,
                       const StepCallback& step) {
    if (!step) {
      return;
    }

    if (GetColocationParam() != YsqlColocationConfig::kNotColocated) {
      for (const auto& colo_prefix : colo_prefixes) {
        step(colo_prefix, colo_option);
      }
    }
    step(non_colo_prefix, non_colo_option);
  }

  // To test PITR against a colocated database, two by default colocated tables and
  // one not colocated table are created where same operations are performed on them.
  void RunTestWithColocatedParam(std::string schedule_id) {
    std::vector<std::string> colocated_prefixes = {"colocated", "colocated2"};
    std::string colocated_option =
        GetColocationParam() == YsqlColocationConfig::kTablegroup ?
                                "TABLEGROUP " + kTablegroupName :
                                "";
    std::string not_colocated_prefix = "not_colocated";
    std::string not_colocated_option = "WITH (COLOCATION = FALSE)";

    ExecuteOnTables(not_colocated_prefix, not_colocated_option, colocated_prefixes,
        colocated_option, ExecBeforeRestoreTS);

    Timestamp time = ASSERT_RESULT(GetCurrentTime());
    LOG(INFO) << "Time noted to restore the database back: " << time;

    ExecuteOnTables(not_colocated_prefix, not_colocated_option, colocated_prefixes,
        colocated_option, ExecAfterRestoreTS);

    LOG(INFO) << "Perform a Restore to the time noted above";
    ASSERT_OK(RestoreSnapshotSchedule(schedule_id, time));

    ASSERT_NE(CheckAfterPITR, nullptr);
    ExecuteOnTables(not_colocated_prefix, not_colocated_option, colocated_prefixes,
        colocated_option, CheckAfterPITR);
  }

  StepCallback ExecBeforeRestoreTS;
  StepCallback ExecAfterRestoreTS;
  StepCallback CheckAfterPITR;
};

// Test for PITR against colocated and non-colocated databases.
class YbAdminSnapshotScheduleTestWithYsqlColocationParam:
    public YbAdminSnapshotScheduleTestWithYsqlParam {};
INSTANTIATE_TEST_CASE_P(
    Colocation, YbAdminSnapshotScheduleTestWithYsqlColocationParam, ::testing::Values(
        ScheduleRestoreTestParams(YsqlColocationConfig::kNotColocated, RestoreType::kPITR),
        ScheduleRestoreTestParams(YsqlColocationConfig::kDBColocated, RestoreType::kPITR),
        ScheduleRestoreTestParams(YsqlColocationConfig::kTablegroup, RestoreType::kPITR)));

// Test for PITR and DB clone against colocated and non-colocated databases.
class YbAdminSnapshotScheduleTestWithYsqlColocationRestoreParam:
    public YbAdminSnapshotScheduleTestWithYsqlParam {
  int HistoryRetentionIntervalSec() override {
    return 30;
  }

  void UpdateMiniClusterOptions(ExternalMiniClusterOptions* opts) override {
    YbAdminSnapshotScheduleTestWithYsqlParam::UpdateMiniClusterOptions(opts);
    // On sanitizer builds clone and schedule snapshots stall master UpdateConsensus for 5-7s.
    // With 5s consensus timeouts this causes master failover (aborting the clone) or leader lease
    // loss long enough for the ysql lease to expire, killing the clone's ysqlsh.
    // Keep the wait RPC timeout above the lease TTL.
    opts->extra_tserver_flags.emplace_back(
        "--wait_for_ysql_backends_catalog_version_client_master_rpc_timeout_ms=120000");
    opts->extra_master_flags.emplace_back("--master_ysql_operation_lease_ttl_ms=60000");
    opts->extra_master_flags.emplace_back("--consensus_rpc_timeout_ms=30000");
    opts->extra_master_flags.emplace_back("--leader_failure_max_missed_heartbeat_periods=60");
  }
};

namespace {

std::string TestParamToString(const testing::TestParamInfo<ScheduleRestoreTestParams>& param_info) {
  return AsString(get<0>(param_info.param)).substr(1) + "_" +
         AsString(get<1>(param_info.param)).substr(1);
}

} // namespace

INSTANTIATE_TEST_CASE_P(
    , YbAdminSnapshotScheduleTestWithYsqlColocationRestoreParam,
    ::testing::Values(
        ScheduleRestoreTestParams(YsqlColocationConfig::kNotColocated, RestoreType::kPITR),
        ScheduleRestoreTestParams(YsqlColocationConfig::kDBColocated, RestoreType::kPITR),
        ScheduleRestoreTestParams(YsqlColocationConfig::kTablegroup, RestoreType::kPITR),
        ScheduleRestoreTestParams(YsqlColocationConfig::kNotColocated, RestoreType::kClone),
        ScheduleRestoreTestParams(YsqlColocationConfig::kDBColocated, RestoreType::kClone)),
    TestParamToString);

TEST_P(YbAdminSnapshotScheduleTestWithYsqlColocationRestoreParam, Pgsql) {
  auto schedule_id = ASSERT_RESULT(PreparePgWithColocatedParam());
  auto conn = ASSERT_RESULT(PgConnect(client::kTableName.namespace_name()));

  ASSERT_OK(conn.Execute("CREATE TABLE test_table (key INT PRIMARY KEY, value TEXT)"));
  ASSERT_OK(conn.Execute("INSERT INTO test_table VALUES (1, 'before')"));

  Timestamp time = ASSERT_RESULT(GetCurrentTime());

  ASSERT_OK(conn.Execute("UPDATE test_table SET value = 'after'"));

  ASSERT_OK(RestoreSnapshotSchedule(schedule_id, time));
  conn = ASSERT_RESULT(ConnectToRestoredDb());

  auto res = ASSERT_RESULT(conn.FetchRow<std::string>("SELECT value FROM test_table"));
  ASSERT_EQ(res, "before");
}

TEST_P(YbAdminSnapshotScheduleTestWithYsqlColocationRestoreParam,
  FailRestoreToBeforeMaximumRetention) {
  // Set restore time to 1 hour before the schedule creation time.
  Timestamp restore_time(
      ASSERT_RESULT(WallClock()->Now()).time_point - MonoDelta::FromHours(1).ToMicroseconds());
  auto schedule_id = ASSERT_RESULT(PreparePgWithColocatedParam());
  auto conn = ASSERT_RESULT(PgConnect(client::kTableName.namespace_name()));
  ASSERT_OK(conn.Execute("CREATE TABLE test_table (key INT PRIMARY KEY, value TEXT)"));
  ASSERT_NOK_STR_CONTAINS(
      RestoreSnapshotSchedule(schedule_id, restore_time),
      "earlier than the minimum allowed restore");
}

TEST_P(YbAdminSnapshotScheduleTestWithYsqlColocationParam, PgsqlDropDatabaseAndSchedule) {
  auto schedule_id = ASSERT_RESULT(PreparePgWithColocatedParam());
  auto conn = ASSERT_RESULT(PgConnect());

  auto res = conn.Execute(Format("DROP DATABASE $0", client::kTableName.namespace_name()));
  ASSERT_NOK(res);
  ASSERT_STR_CONTAINS(res.message().ToBuffer(), "Cannot delete database which has schedule");

  // Once the schedule is deleted, we should be able to drop the database.
  ASSERT_OK(DeleteSnapshotSchedule(schedule_id));
  ASSERT_OK(conn.Execute(Format("DROP DATABASE $0", client::kTableName.namespace_name())));
}

// TODO(asrivastava): This test sometimes fails to delete the table on PITR if we refresh the PG
// connection after the restore.
TEST_P(YbAdminSnapshotScheduleTestWithYsqlColocationParam, PgsqlCreateTable) {
  auto schedule_id = ASSERT_RESULT(PreparePgWithColocatedParam());
  auto conn = ASSERT_RESULT(PgConnect(client::kTableName.namespace_name()));

  ExecAfterRestoreTS = [&conn](const std::string& prefix, const std::string& option) {
    const auto table_name = prefix + "_table";

    ASSERT_OK(conn.ExecuteFormat("CREATE TABLE $0 (key INT PRIMARY KEY, value TEXT) $1",
        table_name, option));
    ASSERT_OK(conn.ExecuteFormat("INSERT INTO $0 VALUES (1, 'before')", table_name));
  };

  CheckAfterPITR = [this, &conn](const std::string& prefix, const std::string& option) {
    const auto table_name = prefix + "_table";

    // Wait for Restore to complete. Applicable only for non-colocated tablets.
    ASSERT_OK(WaitFor([this]() -> Result<bool> {
      bool all_tablets_hidden = true;
      for (size_t i = 0; i < cluster_->num_tablet_servers(); i++) {
        auto proxy = cluster_->GetTServerProxy<tserver::TabletServerServiceProxy>(i);
        tserver::ListTabletsRequestPB req;
        tserver::ListTabletsResponsePB resp;
        rpc::RpcController controller;
        controller.set_timeout(30s);
        RETURN_NOT_OK(proxy.ListTablets(req, &resp, &controller));
        for (const auto& tablet : resp.status_and_schema()) {
          const auto& status = tablet.tablet_status();
          const auto& table_name = status.table_name();
          if (status.namespace_name() == client::kTableName.namespace_name() &&
              table_name.find("colocated.parent") == std::string::npos &&
              table_name.find("colocation.parent") == std::string::npos &&
              table_name.find("tablegroup.parent") == std::string::npos) {
            const auto is_hidden = status.is_hidden();
            LOG(INFO)
                << "Tablet " << status.tablet_id() << " of table " << table_name
                << ", hidden status " << is_hidden;
            all_tablets_hidden = all_tablets_hidden && is_hidden;
          }
        }
      }
      return all_tablets_hidden;
    }, 30s, "Restore failed."));

    ASSERT_NOK(conn.ExecuteFormat("INSERT INTO $0 VALUES (2, 'now')", table_name));
    // A restore bumps pg_yb_catalog_version directly in the sys catalog, bypassing the fast DDL
    // propagation path, so this backend keeps serving its pre-restore catcache until the new
    // version arrives via a heartbeat. Both to_regclass and CREATE TABLE resolve the name through
    // that catcache, so waiting for the former makes the latter see the restored catalog.
    ASSERT_OK(LoggedWaitFor(
        [&conn, &table_name]() -> Result<bool> {
          return conn.FetchRow<bool>(Format("SELECT to_regclass('$0') IS NULL", table_name));
        },
        30s * kTimeMultiplier, "Wait for the restored catalog to reach this backend"));
    ASSERT_OK(conn.ExecuteFormat("CREATE TABLE $0 (key INT PRIMARY KEY, value TEXT) $1",
        table_name, option));
    ASSERT_OK(conn.ExecuteFormat("INSERT INTO $0 VALUES (1, 'after')", table_name));
    auto res = ASSERT_RESULT(conn.FetchRow<std::string>(Format(
        "SELECT value FROM $0 WHERE key = 1", table_name)));
    ASSERT_EQ(res, "after");
  };

  RunTestWithColocatedParam(schedule_id);
}

TEST_P(YbAdminSnapshotScheduleTestWithYsqlColocationRestoreParam, PgsqlDropTable) {
  auto schedule_id = ASSERT_RESULT(PreparePgWithColocatedParam());
  auto conn = ASSERT_RESULT(PgConnect(client::kTableName.namespace_name()));

  ExecBeforeRestoreTS = [&conn](const std::string& prefix, const std::string& option) {
    const auto table_name = prefix + "_table";

    ASSERT_OK(conn.ExecuteFormat("CREATE TABLE $0 (key INT PRIMARY KEY, value TEXT) $1",
        table_name, option));
    ASSERT_OK(conn.ExecuteFormat("INSERT INTO $0 VALUES (1, 'before')", table_name));
  };

  ExecAfterRestoreTS = [&conn](const std::string& prefix, const std::string& option) {
    const auto table_name = prefix + "_table";

    ASSERT_OK(conn.ExecuteFormat("DROP TABLE $0", table_name));
  };

  CheckAfterPITR = [this](const std::string& prefix, const std::string& option) {
    auto conn = ASSERT_RESULT(ConnectToRestoredDb());
    const auto table_name = prefix + "_table";

    auto res = ASSERT_RESULT(conn.FetchRow<std::string>(Format(
        "SELECT value FROM $0 WHERE key = 1", table_name)));
    ASSERT_EQ(res, "before");
    ASSERT_OK(conn.ExecuteFormat("UPDATE $0 SET value = 'after'", table_name));
    res = ASSERT_RESULT(conn.FetchRow<std::string>(Format(
        "SELECT value FROM $0 WHERE key = 1", table_name)));
    ASSERT_EQ(res, "after");
  };

  RunTestWithColocatedParam(schedule_id);
}

TEST_P(YbAdminSnapshotScheduleTestWithYsqlColocationParam, FailAfterMigration) {
  auto schedule_id = ASSERT_RESULT(PreparePgWithColocatedParam());
  auto conn = ASSERT_RESULT(PgConnect(client::kTableName.namespace_name()));

  Timestamp time = ASSERT_RESULT(GetCurrentTime());
  LOG(INFO) << "Save time to restore to: " << time;

  LOG(INFO) << "Insert new row into pb_yg_migration table";
  ASSERT_OK(conn.Execute(
      "BEGIN;\n"
      "SET LOCAL yb_non_ddl_txn_for_sys_tables_allowed TO true;\n"
      "INSERT INTO pg_yb_migration (major, minor, name) VALUES (2147483640, 0, 'version n');\n"
      "COMMIT;"));
  LOG(INFO) << "Assert restore for time " << time
            << " fails because of new row in pg_yb_migration";

  auto restore_status = RestoreSnapshotSchedule(schedule_id, time);
  ASSERT_NOK(restore_status);

  ASSERT_STR_CONTAINS(
      restore_status.message().ToBuffer(), "Unable to restore as YSQL upgrade was performed");
}

TEST_P(YbAdminSnapshotScheduleTestWithYsqlColocationRestoreParam, PgsqlCreateIndex) {
  auto schedule_id = ASSERT_RESULT(PreparePgWithColocatedParam());
  auto conn = ASSERT_RESULT(PgConnect(client::kTableName.namespace_name()));

  ExecBeforeRestoreTS = [&conn](const std::string& prefix, const std::string& option) {
    const auto table_name = prefix + "_table";

    ASSERT_OK(conn.ExecuteFormat("CREATE TABLE $0 (key INT PRIMARY KEY, value TEXT) $1",
        table_name, option));
    ASSERT_OK(conn.ExecuteFormat("INSERT INTO $0 VALUES (1, 'before')", table_name));
  };

  ExecAfterRestoreTS = [&conn](const std::string& prefix, const std::string& option) {
    const auto table_name = prefix + "_table";
    const auto table_idx_name = prefix + "_table_idx";

    ASSERT_OK(conn.ExecuteFormat("CREATE INDEX $0 ON $1 (value)", table_idx_name, table_name));

    // Scans should use the index now.
    const auto is_index_scan = ASSERT_RESULT(
        conn.HasIndexScan(Format("SELECT value FROM $0 where value='before'", table_name)));
    LOG(INFO) << "Scans uses index scan " << is_index_scan;
    ASSERT_TRUE(is_index_scan);
  };

  CheckAfterPITR = [this](const std::string& prefix, const std::string& option) {
    auto conn = ASSERT_RESULT(ConnectToRestoredDb());
    const auto table_name = prefix + "_table";
    const auto table_idx_name = prefix + "_table_idx";

    auto res = ASSERT_RESULT(conn.FetchRow<std::string>(Format(
        "SELECT value FROM $0", table_name)));
    ASSERT_EQ(res, "before");

    // Scans should not use index. Waiting for upto 5
    // HBs for this to take effect.
    ASSERT_OK(WaitFor([&conn, &table_name]() -> Result<bool> {
      const auto is_index_scan = VERIFY_RESULT(
          conn.HasIndexScan(Format("SELECT value FROM $0 where value='before'", table_name)));
      LOG(INFO) << "Post restore scans uses index scan " << is_index_scan;
      return !is_index_scan;
    }, 5s * kTimeMultiplier, "Wait for scans to not use the index"));

    ASSERT_OK(conn.ExecuteFormat("CREATE INDEX $0 ON $1 (value)", table_idx_name, table_name));
    ASSERT_OK(conn.ExecuteFormat("UPDATE $0 SET value = 'after'", table_name));

    // Scans should use index.
    const auto is_index_scan = ASSERT_RESULT(
        conn.HasIndexScan(Format("SELECT value FROM $0 where value='after'", table_name)));
    LOG(INFO) << "Scans uses index scan " << is_index_scan;
    ASSERT_TRUE(is_index_scan);

    res = ASSERT_RESULT(conn.FetchRow<std::string>(Format("SELECT value FROM $0", table_name)));
    ASSERT_EQ(res, "after");
  };

  RunTestWithColocatedParam(schedule_id);
}

TEST_P(YbAdminSnapshotScheduleTestWithYsqlColocationRestoreParam, PgsqlDropIndex) {
  auto schedule_id = ASSERT_RESULT(PreparePgWithColocatedParam());
  auto conn = ASSERT_RESULT(PgConnect(client::kTableName.namespace_name()));

  ExecBeforeRestoreTS = [&conn](const std::string& prefix, const std::string& option) {
    const auto table_name = prefix + "_table";
    const auto table_idx_name = prefix + "_table_idx";

    ASSERT_OK(conn.ExecuteFormat("CREATE TABLE $0 (key INT PRIMARY KEY, value TEXT) $1",
        table_name, option));
    ASSERT_OK(conn.ExecuteFormat("CREATE INDEX $0 ON $1 (value)", table_idx_name, table_name));
    ASSERT_OK(conn.ExecuteFormat("INSERT INTO $0 VALUES (1, 'before')", table_name));
  };

  ExecAfterRestoreTS = [&conn](const std::string& prefix, const std::string& option) {
    const auto table_name = prefix + "_table";
    const auto table_idx_name = prefix + "_table_idx";

    ASSERT_OK(conn.ExecuteFormat("DROP INDEX $0", table_idx_name));

    // Reads should not use the index scan.
    const auto is_index_scan = ASSERT_RESULT(
        conn.HasIndexScan(Format("SELECT value FROM $0 where value='before'", table_name)));
    LOG(INFO) << "Post drop scans uses index scan " << is_index_scan;
    ASSERT_FALSE(is_index_scan);
  };

  CheckAfterPITR = [this](const std::string& prefix, const std::string& option) {
    auto conn = ASSERT_RESULT(ConnectToRestoredDb());
    const auto table_name = prefix + "_table";
    const auto table_idx_name = prefix + "_table_idx";

    // Reads should use the index scan now. Waiting for upto 5
    // HBs for this to take effect.
    ASSERT_OK(WaitFor([&conn, &table_name]() -> Result<bool> {
      const auto is_index_scan = VERIFY_RESULT(
          conn.HasIndexScan(Format("SELECT value FROM $0 where value='before'", table_name)));
      LOG(INFO) << "Post restore scans uses index scan " << is_index_scan;
      return is_index_scan;
    }, 5s * kTimeMultiplier, "Wait for scans to use the index"));

    auto res = ASSERT_RESULT(conn.FetchRow<std::string>(Format(
        "SELECT value FROM $0", table_name)));
    ASSERT_EQ(res, "before");
    ASSERT_NOK(conn.ExecuteFormat("CREATE INDEX $0 ON $1 (value)", table_idx_name, table_name));
    ASSERT_OK(conn.ExecuteFormat("INSERT INTO $0 VALUES (2, 'after')", table_name));
    res = ASSERT_RESULT(conn.FetchRow<std::string>(Format(
        "SELECT value FROM $0 WHERE key = 2", table_name)));
    ASSERT_EQ(res, "after");

    const auto is_index_scan = ASSERT_RESULT(
        conn.HasIndexScan(Format("SELECT value FROM $0 where value='after'", table_name)));
    ASSERT_TRUE(is_index_scan);
  };

  RunTestWithColocatedParam(schedule_id);
}

TEST_P(YbAdminSnapshotScheduleTestWithYsqlColocationRestoreParam, PgsqlAddColumn) {
  auto schedule_id = ASSERT_RESULT(PreparePgWithColocatedParam());
  auto conn = ASSERT_RESULT(PgConnect(client::kTableName.namespace_name()));

  ExecBeforeRestoreTS = [&conn](const std::string& prefix, const std::string& option) {
    const auto table_name = prefix + "_table";

    LOG(INFO) << "Create a table and insert data";
    ASSERT_OK(conn.ExecuteFormat("CREATE TABLE $0 (key INT PRIMARY KEY, value TEXT) $1",
        table_name, option));
    ASSERT_OK(conn.ExecuteFormat("INSERT INTO $0 VALUES (1, 'before')", table_name));
  };

  ExecAfterRestoreTS = [&conn](const std::string& prefix, const std::string& option) {
    const auto table_name = prefix + "_table";

    LOG(INFO) << "Alter the table -> Add 'value2' column";
    ASSERT_OK(conn.ExecuteFormat("ALTER TABLE $0 ADD COLUMN value2 TEXT", table_name));
    ASSERT_OK(conn.ExecuteFormat("UPDATE $0 SET value = 'now'", table_name));
    ASSERT_OK(conn.ExecuteFormat("UPDATE $0 SET value2 = 'now2'", table_name));
    auto res = ASSERT_RESULT(conn.FetchRow<std::string>(Format(
        "SELECT value2 FROM $0", table_name)));
    ASSERT_EQ(res, "now2");
  };

  CheckAfterPITR = [this](const std::string& prefix, const std::string& option) {
    auto conn = ASSERT_RESULT(ConnectToRestoredDb());
    const auto table_name = prefix + "_table";

    LOG(INFO) << "Select data from the table after restore";
    auto res = ASSERT_RESULT(conn.FetchRow<std::string>(Format(
        "SELECT value FROM $0", table_name)));
    ASSERT_EQ(res, "before");

    LOG(INFO) << "Insert data to the table after restore";
    ASSERT_OK(conn.ExecuteFormat("INSERT INTO $0 VALUES (2, 'one more')", table_name));

    // There might be a transient period when we get stale data before
    // the new catalog version gets propagated to all tservers via heartbeats.
    const auto query_template = Format(
        "INSERT INTO $0 VALUES ($$0, 'again one more', 'new_value')", table_name);
    ASSERT_OK(WaitForInsertQueryToStopWorking(query_template, &conn, 3));

    ASSERT_NOK(conn.FetchRow<std::string>(Format("SELECT value2 FROM $0", table_name)));
  };

  RunTestWithColocatedParam(schedule_id);
}

TEST_P(YbAdminSnapshotScheduleTestWithYsqlColocationRestoreParam, PgsqlDeleteColumn) {
  auto schedule_id = ASSERT_RESULT(PreparePgWithColocatedParam());
  auto conn = ASSERT_RESULT(PgConnect(client::kTableName.namespace_name()));

  ExecBeforeRestoreTS = [&conn](const std::string& prefix, const std::string& option) {
    const auto table_name = prefix + "_table";

    LOG(INFO) << "Create a table and insert data";
    ASSERT_OK(conn.ExecuteFormat("CREATE TABLE $0 (key INT PRIMARY KEY, value TEXT) $1",
        table_name, option));
    ASSERT_OK(conn.ExecuteFormat("INSERT INTO $0 VALUES (1, 'before')", table_name));
  };

  ExecAfterRestoreTS = [&conn](const std::string& prefix, const std::string& option) {
    const auto table_name = prefix + "_table";

    LOG(INFO) << "Alter the table -> Drop 'value' column";
    ASSERT_OK(conn.ExecuteFormat("ALTER TABLE $0 DROP COLUMN value", table_name));
    auto query_and_result = conn.FetchRow<std::string>(Format(
        "SELECT value FROM $0", table_name));
    ASSERT_FALSE(query_and_result.ok());
    ASSERT_STR_CONTAINS(query_and_result.status().ToString(), "does not exist");

    LOG(INFO) << "Reading Rows";
    auto select_res = ASSERT_RESULT(conn.FetchRow<int32_t>(
        Format("SELECT * FROM $0", table_name)));
    LOG(INFO) << "Read result: " << select_res;
    ASSERT_EQ(select_res, 1);

    auto insert_status = conn.ExecuteFormat("INSERT INTO $0 VALUES (2, 'new_value')", table_name);
    ASSERT_FALSE(insert_status.ok());
    ASSERT_STR_CONTAINS(insert_status.ToString(), "more expressions than target columns");
  };

  CheckAfterPITR = [this](const std::string& prefix, const std::string& option) {
    auto conn = ASSERT_RESULT(ConnectToRestoredDb());
    const auto table_name = prefix + "_table";

    LOG(INFO) << "Select data from the table after restore";
    const auto query = Format("SELECT value FROM $0", table_name);
    // There might be a transient period when we get stale data before
    // the new catalog version gets propagated to all tservers via heartbeats.
    ASSERT_OK(WaitForSelectQueryToMatchExpectation(query, "before", &conn));

    // We should now be able to insert with restored column.
    ASSERT_OK(conn.ExecuteFormat("INSERT INTO $0 VALUES (2, 'next value')", table_name));
  };

  RunTestWithColocatedParam(schedule_id);
}

TEST_P(
    YbAdminSnapshotScheduleTestWithYsqlColocationRestoreParam,
    PgsqlDeleteColumnWithMissingDefault) {
  auto schedule_id = ASSERT_RESULT(PreparePgWithColocatedParam());
  auto conn = ASSERT_RESULT(PgConnect(client::kTableName.namespace_name()));

  ExecBeforeRestoreTS = [&conn](const std::string& prefix, const std::string& option) {
    const auto table_name = prefix + "_table";

    LOG(INFO) << "Create a table and insert data";
    ASSERT_OK(conn.ExecuteFormat("CREATE TABLE $0 (key INT PRIMARY KEY) $1",
        table_name, option));
    // Insert a row.
    ASSERT_OK(conn.ExecuteFormat("INSERT INTO $0 VALUES (1)", table_name));
    // Add a column with a missing default value.
    ASSERT_OK(conn.ExecuteFormat(
        "ALTER TABLE $0 ADD COLUMN value TEXT DEFAULT 'default'", table_name));
    // Insert some rows with explicitly set values and nulls for the new column.
    ASSERT_OK(conn.ExecuteFormat(
        "INSERT INTO $0 VALUES (2, null), (3, 'not_default')", table_name));
  };

  ExecAfterRestoreTS = [&conn](const std::string& prefix, const std::string& option) {
    const auto table_name = prefix + "_table";

    LOG(INFO) << "Alter the table -> Drop 'value' column";
    // Drop the column.
    ASSERT_OK(conn.ExecuteFormat("ALTER TABLE $0 DROP COLUMN value", table_name));
    // Verify that we cannot read the column.
    auto query_and_result = conn.FetchRow<std::string>(Format(
        "SELECT value FROM $0", table_name));
    ASSERT_FALSE(query_and_result.ok());
    ASSERT_STR_CONTAINS(query_and_result.status().ToString(), "does not exist");
    // Verify that we cannot insert into the column.
    auto insert_status = conn.ExecuteFormat("INSERT INTO $0 VALUES (4, 'new_value')", table_name);
    ASSERT_FALSE(insert_status.ok());
    ASSERT_STR_CONTAINS(insert_status.ToString(), "more expressions than target columns");
  };

  CheckAfterPITR = [this](const std::string& prefix, const std::string& option) {
    auto conn = ASSERT_RESULT(ConnectToRestoredDb());
    const auto table_name = prefix + "_table";

    LOG(INFO) << "Select data from the table after restore";
    // Verify that the missing default values are restored correctly.
    const auto query = Format("SELECT value FROM $0", table_name);
    // There might be a transient period when we get stale data before
    // the new catalog version gets propagated to all tservers via heartbeats.
    ASSERT_OK(WaitForSelectQueryToMatchExpectation(query + " WHERE key = 1", "default", &conn));
    ASSERT_EQ(ASSERT_RESULT(conn.FetchRow<std::optional<std::string>>(query + " WHERE key = 2")),
              std::nullopt);
    ASSERT_EQ(ASSERT_RESULT(
        conn.FetchRow<std::string>(query + " WHERE key = 3")), "not_default");
    // We should now be able to insert with restored column.
    ASSERT_OK(conn.ExecuteFormat("INSERT INTO $0 VALUES (4, 'new_value')", table_name));
  };

  RunTestWithColocatedParam(schedule_id);
}

TEST_P(YbAdminSnapshotScheduleTestWithYsqlColocationRestoreParam, PgsqlRenameTable) {
  auto schedule_id = ASSERT_RESULT(PreparePgWithColocatedParam());
  auto conn = ASSERT_RESULT(PgConnect(client::kTableName.namespace_name()));

  LOG(INFO) << "Create table 'test_table' and insert a row";
  ASSERT_OK(conn.Execute("CREATE TABLE test_table (key INT PRIMARY KEY, value TEXT)"));
  ASSERT_OK(conn.Execute("INSERT INTO test_table VALUES (1, 'before')"));

  Timestamp time = ASSERT_RESULT(GetCurrentTime());
  LOG(INFO) << "Time to restore back: " << time;

  LOG(INFO) << "Alter table 'test_table' -> Rename table to 'new_table'";
  ASSERT_OK(conn.Execute("ALTER TABLE test_table RENAME TO new_table"));

  auto renamed_value = ASSERT_RESULT(
      conn.FetchRow<std::string>("SELECT value FROM new_table"));
  LOG(INFO) << "Read result: " << renamed_value;
  ASSERT_EQ(renamed_value, "before");

  auto result_with_old_name = conn.FetchRow<std::string>("SELECT value FROM test_table");
  ASSERT_FALSE(result_with_old_name.ok());

  ASSERT_OK(RestoreSnapshotSchedule(schedule_id, time));
  conn = ASSERT_RESULT(ConnectToRestoredDb());

  LOG(INFO) << "Select data from table after restore";
  // There might be a transient period when we get stale data before
  // the new catalog and schema version gets propagated to all tservers via heartbeats.
  std::string select_query = "SELECT value FROM test_table";
  ASSERT_OK(WaitForSelectQueryToMatchExpectation(select_query, "before", &conn));

  auto restore_result = conn.FetchRow<std::string>("SELECT value FROM new_table");
  ASSERT_FALSE(restore_result.ok());
  ASSERT_STR_CONTAINS(restore_result.status().ToString(), "does not exist");

  LOG(INFO) << "Insert data to table after restore";
  auto insert_status = conn.Execute("INSERT INTO new_table VALUES (2, 'new value')");
  ASSERT_FALSE(insert_status.ok());
  ASSERT_STR_CONTAINS(insert_status.ToString(), "does not exist");

  ASSERT_OK(conn.Execute("INSERT INTO test_table VALUES (2, 'new value')"));
}

TEST_P(YbAdminSnapshotScheduleTestWithYsqlColocationRestoreParam, RestoreWithBackfillingIndex) {
  // Test restoring to a point in time when the index is backfilling.
  auto schedule_id = ASSERT_RESULT(PreparePgWithColocatedParam());
  auto conn = ASSERT_RESULT(PgConnect(client::kTableName.namespace_name()));
  ASSERT_OK(cluster_->SetFlagOnMasters("TEST_delay_clearing_fully_applied_ms", "3000"));

  // Master rejects backends catalog version waits for a lease TTL after becoming leader.
  // Absorb that delay here, so it does not shift restore_time out of the backfill.
  ASSERT_OK(conn.Execute("CREATE TABLE warmup_table (key INT PRIMARY KEY)"));
  ASSERT_OK(conn.Execute("CREATE INDEX warmup_table_idx ON warmup_table (key)"));

  ASSERT_OK(conn.Execute("CREATE TABLE test_table (key INT PRIMARY KEY, value TEXT)"));
  ASSERT_OK(conn.Execute("INSERT INTO test_table "
      "SELECT generate_series(1, 100), md5(random()::text)"));

  // The restore time below is the wall-clock midpoint of CREATE INDEX. Left alone, the backfill is
  // a ~3 s slice of a DDL that spends most of its time waiting for backends to reach the new
  // catalog version, so whether the midpoint lands inside it depends on cluster timing (on ASAN
  // with a single master it missed by 0.2 s). Stretching the backfill well past that wait keeps
  // the midpoint inside it.
  ASSERT_OK(cluster_->SetFlagOnTServers("TEST_slowdown_backfill_by_ms", "20000"));

  // Clone to half way through the backfill.
  auto t1 = ASSERT_RESULT(GetCurrentTime());
  ASSERT_OK(conn.Execute("CREATE INDEX test_table_idx ON test_table (value)"));
  auto t2 = ASSERT_RESULT(GetCurrentTime());
  auto restore_time = Timestamp((t1.ToInt64() + t2.ToInt64()) / 2);
  auto s = RestoreSnapshotSchedule(schedule_id, restore_time);
  if (GetRestoreType() == RestoreType::kClone) {
    // Change this to assert ok after #28814.
    ASSERT_NOK_STR_CONTAINS(s, "is in altering state");
  } else {
    ASSERT_OK(s);
  }
  // Assert this in both cases after #28814 and #29037.
  // conn = ASSERT_RESULT(ConnectToRestoredDb());
  // auto count = ASSERT_RESULT(conn.FetchRow<int64_t>("SELECT count(*) FROM test_table"));
  // ASSERT_EQ(count, 100);
}

TEST_P(YbAdminSnapshotScheduleTestWithYsqlColocationRestoreParam, PgsqlRenameColumn) {
  auto schedule_id = ASSERT_RESULT(PreparePgWithColocatedParam());
  auto conn = ASSERT_RESULT(PgConnect(client::kTableName.namespace_name()));

  LOG(INFO) << "Create table 'test_table' and insert a row";
  ASSERT_OK(conn.Execute("CREATE TABLE test_table (key INT PRIMARY KEY, value TEXT)"));
  ASSERT_OK(conn.Execute("INSERT INTO test_table VALUES (1, 'before')"));

  Timestamp time = ASSERT_RESULT(GetCurrentTime());
  LOG(INFO) << "Time to restore back: " << time;

  LOG(INFO) << "Alter table 'test_table' -> Rename 'value' column to 'value2'";
  ASSERT_OK(conn.Execute("ALTER TABLE test_table RENAME COLUMN value TO value2"));

  auto result_with_old_name = conn.FetchRow<std::string>("SELECT value FROM test_table");
  ASSERT_FALSE(result_with_old_name.ok());
  ASSERT_STR_CONTAINS(result_with_old_name.status().ToString(), "does not exist");

  LOG(INFO) << "Reading Rows";
  auto select_res = ASSERT_RESULT(conn.FetchRow<std::string>("SELECT value2 FROM test_table"));
  LOG(INFO) << "Read result: " << select_res << ", expected: before";
  ASSERT_EQ(select_res, "before");

  ASSERT_OK(RestoreSnapshotSchedule(schedule_id, time));
  conn = ASSERT_RESULT(ConnectToRestoredDb());

  LOG(INFO) << "Select data from table after restore";
  std::string query = "SELECT value FROM test_table";
  // There might be a transient period when we get stale data before
  // the new catalog version gets propagated to all tservers via heartbeats.
  ASSERT_OK(WaitForSelectQueryToMatchExpectation(query, "before", &conn));

  LOG(INFO) << "Insert data to table after restore";
  auto insert_res = conn.Execute("INSERT INTO test_table(key, value2) VALUES (2, 'new_value')");
  ASSERT_FALSE(insert_res.ok());
  ASSERT_STR_CONTAINS(insert_res.ToString(), "does not exist");

  ASSERT_OK(conn.Execute("INSERT INTO test_table(key, value) VALUES (2, 'new_value')"));
}

TEST_P(YbAdminSnapshotScheduleTestWithYsqlColocationRestoreParam, PgsqlRenameColumnWithIndex) {
  auto schedule_id = ASSERT_RESULT(PreparePgWithColocatedParam());
  auto conn = ASSERT_RESULT(PgConnect(client::kTableName.namespace_name()));

  ASSERT_OK(
      conn.Execute("CREATE TABLE test_table (key INT PRIMARY KEY, value TEXT);"
                   "INSERT INTO test_table VALUES (1, 'before');"
                   "CREATE INDEX test_table_idx ON test_table (value)"));

  const auto time = ASSERT_RESULT(GetCurrentTime());
  LOG(INFO) << "Time to restore back: " << time;

  LOG(INFO) << "Alter table 'test_table' -> Rename 'value' column to 'value2'";
  ASSERT_OK(conn.Execute("ALTER TABLE test_table RENAME COLUMN value TO value2"));
  const std::string query = "SELECT value FROM test_table";
  ASSERT_NOK_STR_CONTAINS(conn.FetchRow<std::string>(query), "does not exist");

  auto select_res = ASSERT_RESULT(conn.FetchRow<std::string>("SELECT value2 FROM test_table"));
  ASSERT_EQ(select_res, "before");

  ASSERT_OK(RestoreSnapshotSchedule(schedule_id, time));
  conn = ASSERT_RESULT(ConnectToRestoredDb());

  LOG(INFO) << "Select data from table after restore";
  // There might be a transient period when we get stale data before
  // the new catalog version gets propagated to all tservers via heartbeats.
  ASSERT_OK(WaitForSelectQueryToMatchExpectation(query, "before", &conn));

  LOG(INFO) << "Insert data to table after restore";
  ASSERT_NOK_STR_CONTAINS(
      conn.Execute("INSERT INTO test_table(key, value2) VALUES (2, 'new_value')"),
      "does not exist");
  const auto is_index_scan =
      ASSERT_RESULT(conn.HasIndexScan("SELECT * FROM test_table where value = 'before'"));
  ASSERT_TRUE(is_index_scan);
  ASSERT_OK(conn.Execute("INSERT INTO test_table(key, value) VALUES (2, 'new_value')"));
}

TEST_P(YbAdminSnapshotScheduleTestWithYsqlColocationRestoreParam, PgsqlSetDefault) {
  auto schedule_id = ASSERT_RESULT(PreparePgWithColocatedParam());
  auto conn = ASSERT_RESULT(PgConnect(client::kTableName.namespace_name()));

  LOG(INFO) << "Create table and insert a row";
  ASSERT_OK(conn.Execute("CREATE TABLE test_table (key INT PRIMARY KEY, value TEXT)"));
  ASSERT_OK(conn.Execute("INSERT INTO test_table VALUES (1, 'before')"));

  Timestamp time = ASSERT_RESULT(GetCurrentTime());
  LOG(INFO) << "Time noted to to restore the database: " << time;

  LOG(INFO) << "Alter table and set a default value to the value column";
  ASSERT_OK(conn.Execute("ALTER TABLE test_table ALTER COLUMN value SET DEFAULT 'default_value'"));

  LOG(INFO) << "Insert a row without providing a value for the default column";
  ASSERT_OK(conn.Execute("INSERT INTO test_table VALUES (2)"));

  LOG(INFO) << "Fetch the row inserted above and verify default value is inserted correctly";
  auto res = ASSERT_RESULT(conn.FetchRow<std::string>(
      "SELECT value FROM test_table WHERE key=2"));
  ASSERT_EQ(res, "default_value");

  LOG(INFO) << "Perform a Restore to the time noted above";
  ASSERT_OK(RestoreSnapshotSchedule(schedule_id, time));
  conn = ASSERT_RESULT(ConnectToRestoredDb());

  LOG(INFO) << "Insert a new row and verify that the default clause is no longer present";
  // There might be a transient period when we get stale data before
  // the new catalog version gets propagated to all tservers via heartbeats.
  std::string insert_query_template = "INSERT INTO test_table VALUES ($0)";
  std::string select_query_template = "SELECT value FROM test_table WHERE key=$0";
  ASSERT_OK(WaitForInsertQueryToMatchExpectation(
      insert_query_template, select_query_template, 3, std::nullopt, &conn));

  LOG(INFO) << "Verify that the row with key=2 is no longer present after restore";
  ASSERT_NOK(conn.FetchRow<std::string>("SELECT * FROM test_table where key=2"));
}

TEST_P(YbAdminSnapshotScheduleTestWithYsqlColocationRestoreParam, PgsqlDropDefault) {
  auto schedule_id = ASSERT_RESULT(PreparePgWithColocatedParam());
  auto conn = ASSERT_RESULT(PgConnect(client::kTableName.namespace_name()));

  ExecBeforeRestoreTS = [&conn](const std::string& prefix, const std::string& option) {
    const auto table_name = prefix + "_table";

    LOG(INFO) << "Create a table with default on the value column and insert a row";
    ASSERT_OK(conn.ExecuteFormat(
        "CREATE TABLE $0 (key INT PRIMARY KEY, value TEXT default('default_value')) $1",
        table_name, option));
    ASSERT_OK(conn.ExecuteFormat("INSERT INTO $0 VALUES (1)", table_name));

    LOG(INFO) << "Verify default value is set correctly";
    auto res = ASSERT_RESULT(conn.FetchRow<std::string>(Format(
        "SELECT value FROM $0 WHERE key=1", table_name)));
    ASSERT_EQ(res, "default_value");
  };

  ExecAfterRestoreTS = [&conn](const std::string& prefix, const std::string& option) {
    const auto table_name = prefix + "_table";

    LOG(INFO) << "Alter the table -> Drop the default value on the column 'value'";
    ASSERT_OK(conn.ExecuteFormat("ALTER TABLE $0 ALTER COLUMN value DROP DEFAULT", table_name));
    ASSERT_OK(conn.ExecuteFormat("INSERT INTO $0 VALUES (2)", table_name));

    LOG(INFO) << "Verify default is dropped correctly";
    auto res2 = ASSERT_RESULT(conn.FetchRow<std::optional<std::string>>(Format(
        "SELECT value FROM $0 where key=2", table_name)));
    ASSERT_EQ(res2, std::nullopt);
  };

  CheckAfterPITR = [this](const std::string& prefix, const std::string& option) {
    auto conn = ASSERT_RESULT(ConnectToRestoredDb());
    const auto table_name = prefix + "_table";

    LOG(INFO) << "Insert a row and verify that the default clause is still present";
    // There might be a transient period when we get stale data before
    // the new catalog version gets propagated to all tservers via heartbeats.
    const auto insert_query_template = Format("INSERT INTO $0 VALUES ($$0)", table_name);
    const auto select_query_template = Format("SELECT value FROM $0 WHERE key=$$0", table_name);
    ASSERT_OK(WaitForInsertQueryToMatchExpectation(
        insert_query_template, select_query_template, 3, "default_value", &conn));

    LOG(INFO) << "Verify that the row with key=2 is no longer present after restore";
    ASSERT_NOK(conn.FetchRow<std::string>(Format("SELECT * FROM $0 where key=2", table_name)));
  };

  RunTestWithColocatedParam(schedule_id);
}

// Check that postgres sys catalog schema is correctly restored during PITR.
TEST_F_EX(YbAdminSnapshotScheduleTest, PgsqlDropDefaultWithPackedRow,
          YbAdminSnapshotScheduleTestWithYsqlAndPackedRow) {
  ASSERT_OK(PrepareCommon());
  ASSERT_OK(CompactTablets(cluster_.get(), 300s * kTimeMultiplier));
  TestPgsqlDropDefault();
  ASSERT_OK(CompactTablets(cluster_.get(), 300s * kTimeMultiplier));

  auto conn = ASSERT_RESULT(PgConnect(client::kTableName.namespace_name()));
  ASSERT_OK(conn.Execute("ALTER TABLE test_table ADD COLUMN v2 TEXT DEFAULT 'v2_default'"));
  ASSERT_OK(conn.Execute("INSERT INTO test_table VALUES (100500)"));
  auto row = ASSERT_RESULT((conn.FetchRow<std::string, std::string>(
      "SELECT value, v2 FROM test_table WHERE key=100500")));
  ASSERT_EQ(row, (decltype(row){"default_value", "v2_default"}));
}

// Check that we restore cleaned metadata correctly.
TEST_F_EX(YbAdminSnapshotScheduleTest, PgsqlAddColumnCompactWithPackedRow,
          YbAdminSnapshotScheduleTestWithYsqlAndPackedRow) {
  auto schedule_id = ASSERT_RESULT(PreparePg());
  auto conn = ASSERT_RESULT(PgConnect(client::kTableName.namespace_name()));
  ASSERT_OK(CreateTestTable(&conn));
  ASSERT_OK(conn.Execute("INSERT INTO test_table VALUES (1, 'one')"));
  ASSERT_OK(conn.Execute("ALTER TABLE test_table ADD COLUMN v2 TEXT"));
  ASSERT_OK(conn.Execute("INSERT INTO test_table VALUES (2, 'two', 'dva')"));

  auto time = ASSERT_RESULT(GetCurrentTime());

  ASSERT_OK(WaitNewSnapshot());

  ASSERT_OK(conn.Execute("ALTER TABLE test_table DROP COLUMN v2"));

  ASSERT_OK(CompactTablets(cluster_.get(), 300s * kTimeMultiplier));
  ASSERT_OK(RestoreSnapshotSchedule(schedule_id, time));
  auto rows = ASSERT_RESULT((conn.FetchRows<int32_t, std::string, std::optional<std::string>>(
      "SELECT * FROM test_table ORDER BY key")));
  ASSERT_EQ(rows, (decltype(rows){{1, "one", std::nullopt}, {2, "two", "dva"}}));
}

void YbAdminSnapshotScheduleTestWithYsqlAndPackedRow::TestCompactAfterRestoringDroppedColumn(
    YsqlColocationConfig colocation) {
  auto schedule_id = ASSERT_RESULT(PreparePg(colocation));
  auto conn = ASSERT_RESULT(PgConnect(client::kTableName.namespace_name()));
  ASSERT_OK(CreateTestTable(&conn));
  ASSERT_OK(conn.Execute("INSERT INTO test_table VALUES (1, 'one'), (2, 'two')"));
  // A compaction discards a deleted column's values written outside packed rows, as an UPDATE
  // writes them.
  ASSERT_OK(conn.Execute("UPDATE test_table SET value = 'updated' WHERE key = 1"));
  auto time = ASSERT_RESULT(GetCurrentTime());

  // The restore rolls back the table's next column id, so v3 below gets the id of extra.
  ASSERT_OK(conn.Execute("ALTER TABLE test_table ADD COLUMN extra TEXT"));
  ASSERT_OK(conn.Execute("ALTER TABLE test_table DROP COLUMN extra"));
  ASSERT_OK(conn.Execute("ALTER TABLE test_table DROP COLUMN value"));

  ASSERT_OK(RestoreSnapshotSchedule(schedule_id, time));
  // A DDL fails on a catalog cache from before the restore, and until the tserver sees the catalog
  // version that the restore bumped.
  conn = ASSERT_RESULT(PgConnect(client::kTableName.namespace_name()));
  ASSERT_OK(WaitForSelectQueryToMatchExpectation(
      "SELECT value FROM test_table WHERE key = 1", "updated", &conn));
  ASSERT_OK(WaitForInsertQueryToSucceed("ALTER TABLE test_table ADD COLUMN v3 TEXT", &conn));
  ASSERT_OK(conn.Execute("UPDATE test_table SET v3 = 'v3_' || key"));

  // A tablet's history cutoff stops at the latest snapshot of the schedule that the tablet has
  // created. The schedule lists a snapshot while it is still being created, so wait for a new one
  // to complete, which moves the cutoff past the drops.
  ASSERT_OK(WaitNewSnapshot(schedule_id));
  auto schedule = ASSERT_RESULT(GetSnapshotSchedule(schedule_id));
  auto snapshots = ASSERT_RESULT(GetMemberAsArray(schedule, "snapshots"));
  std::string snapshot_id{ASSERT_RESULT(GetMemberAsStr(snapshots[snapshots.Size() - 1], "id"))};
  ASSERT_OK(WaitFor([this, &snapshot_id]() -> Result<bool> {
    auto all_snapshots = VERIFY_RESULT(ListSnapshots());
    for (const auto& snapshot : all_snapshots.GetArray()) {
      if (VERIFY_RESULT(GetMemberAsStr(snapshot, "id")) == snapshot_id) {
        return VERIFY_RESULT(GetMemberAsStr(snapshot, "state")) == "COMPLETE";
      }
    }
    return false;
  }, 60s * kTimeMultiplier, "Wait for the new snapshot to complete"));
  ASSERT_OK(CompactTablets(cluster_.get(), 300s * kTimeMultiplier));
  auto rows = ASSERT_RESULT((conn.FetchRows<int32_t, std::string, std::string>(
      "SELECT key, value, v3 FROM test_table ORDER BY key")));
  ASSERT_EQ(rows, (decltype(rows){{1, "updated", "v3_1"}, {2, "two", "v3_2"}}));
}

TEST_F_EX(YbAdminSnapshotScheduleTest, PgsqlCompactAfterRestoringDroppedColumn,
          YbAdminSnapshotScheduleTestWithYsqlAndPackedRow) {
  TestCompactAfterRestoringDroppedColumn(YsqlColocationConfig::kNotColocated);
}

TEST_F_EX(YbAdminSnapshotScheduleTest, PgsqlCompactAfterRestoringDroppedColumnColocated,
          YbAdminSnapshotScheduleTestWithYsqlAndPackedRow) {
  TestCompactAfterRestoringDroppedColumn(YsqlColocationConfig::kDBColocated);
}

TEST_F_EX(YbAdminSnapshotScheduleTest, PgsqlSingleColumnUpdate,
          YbAdminSnapshotScheduleTestWithYsqlAndPackedRow) {
  auto schedule_id = ASSERT_RESULT(PreparePg());
  {
    auto conn = ASSERT_RESULT(PgConnect(client::kTableName.namespace_name()));
    // Create a sequence.
    ASSERT_OK(conn.Execute("CREATE SEQUENCE seq_1 INCREMENT 5 START 10"));
  }
  // Note down the restore time.
  Timestamp time(ASSERT_RESULT(WallClock()->Now()).time_point);

  // Now get next val in new connection.
  {
    auto conn = ASSERT_RESULT(PgConnect(client::kTableName.namespace_name()));
    auto result = ASSERT_RESULT(conn.FetchRow<int64_t>("SELECT nextval('seq_1')"));
    LOG(INFO) << "First value of sequence " << result;
    ASSERT_EQ(result, 10);
  }

  // Restore to noted time.
  ASSERT_OK(RestoreSnapshotSchedule(schedule_id, time));

  // Open a new connection and get the next value.
  {
    auto conn = ASSERT_RESULT(PgConnect(client::kTableName.namespace_name()));
    auto result = ASSERT_RESULT(conn.FetchRow<int64_t>("SELECT nextval('seq_1')"));
    LOG(INFO) << "First value of sequence post restore " << result;
    ASSERT_EQ(result, 510);
  }
}

TEST_F_EX(YbAdminSnapshotScheduleTest, PgsqlTestMonotonicSequence,
          YbAdminSnapshotScheduleTestWithYsqlAndPackedRow) {
  auto schedule_id = ASSERT_RESULT(PreparePg());
  auto conn = ASSERT_RESULT(PgConnect(client::kTableName.namespace_name()));
  ASSERT_OK(conn.Execute("CREATE SEQUENCE seq_1"));
  // last_value column in sequences_data table should be 1 currently.
  // Record this timestamp for restoration.
  Timestamp time = ASSERT_RESULT(GetCurrentTime());

  // Once I read in the first value, last_values should change to 100
  // (since caches are of size 100). Read 50 values.
  for (int i = 1; i <= 50; i++) {
    auto result = ASSERT_RESULT(conn.FetchRow<int64_t>("SELECT nextval('seq_1')"));
    LOG(INFO) << "Iteration: " << i << ", seq value: " << result;
    ASSERT_EQ(result, i);
  }

  // Restore to time noted above.
  ASSERT_OK(RestoreSnapshotSchedule(schedule_id, time));

  // The entire data should be wiped out now. Cache should still be at 50.
  // last_value column should not be reverted to 1 but instead remain 100.
  // The first 50 values should be 51,52...,100 due to the cache.
  // Subsequent values should not start from 1 but instead be 101,102...150
  // since last_value was not reverted.
  for (int i = 1; i <= 150; i++) {
    auto result = ASSERT_RESULT(conn.FetchRow<int64_t>("SELECT nextval('seq_1')"));
    LOG(INFO) << "Iteration: " << i << ", seq value: " << result;
    ASSERT_EQ(result, i + 50);
  }
}

void YbAdminSnapshotScheduleTestWithYsql::TestPgsqlDropDefault() {
  auto schedule_id = ASSERT_RESULT(PreparePg());
  auto conn = ASSERT_RESULT(PgConnect(client::kTableName.namespace_name()));

  LOG(INFO) << "Create table with default on the value column and insert a row";
  ASSERT_OK(conn.Execute(
      "CREATE TABLE test_table (key INT PRIMARY KEY, value TEXT default('default_value'))"));
  ASSERT_OK(conn.Execute("INSERT INTO test_table VALUES (1)"));

  LOG(INFO) << "Verify default value is set correctly";
  auto res =
      ASSERT_RESULT(conn.FetchRow<std::string>("SELECT value FROM test_table WHERE key=1"));
  ASSERT_EQ(res, "default_value");

  Timestamp time = ASSERT_RESULT(GetCurrentTime());
  LOG(INFO) << "Time noted to to restore the database: " << time;

  LOG(INFO) << "Alter table and drop the default value on the column value";
  ASSERT_OK(conn.Execute("ALTER TABLE test_table ALTER COLUMN value DROP DEFAULT"));
  ASSERT_OK(conn.Execute("INSERT INTO test_table VALUES (2)"));

  LOG(INFO) << "Verify default is dropped correctly";
  auto res2 = ASSERT_RESULT(conn.FetchRow<std::optional<std::string>>(
      "SELECT value FROM test_table where key=2"));
  ASSERT_EQ(res2, std::nullopt);

  LOG(INFO) << "Perform a Restore to the time noted above";
  ASSERT_OK(RestoreSnapshotSchedule(schedule_id, time));

  LOG(INFO) << "Insert a row and verify that the default clause is still present";
  // There might be a transient period when we get stale data before
  // the new catalog version gets propagated to all tservers via heartbeats.
  std::string insert_query_template = "INSERT INTO test_table VALUES ($0)";
  std::string select_query_template = "SELECT value FROM test_table WHERE key=$0";
  ASSERT_OK(WaitForInsertQueryToMatchExpectation(
      insert_query_template, select_query_template, 3, "default_value", &conn));

  LOG(INFO) << "Verify that the row with key=2 is no longer present after restore";
  auto result_status = conn.FetchRow<std::string>("SELECT * FROM test_table where key=2");
  ASSERT_FALSE(result_status.ok());
}

TEST_P(YbAdminSnapshotScheduleTestWithYsqlColocationRestoreParam, PgsqlSetNotNull) {
  auto schedule_id = ASSERT_RESULT(PreparePgWithColocatedParam());
  auto conn = ASSERT_RESULT(PgConnect(client::kTableName.namespace_name()));

  LOG(INFO) << "Create a table and insert data";
  ASSERT_OK(conn.Execute(
      "CREATE TABLE test_table (key INT PRIMARY KEY, value TEXT)"));
  ASSERT_OK(conn.Execute("INSERT INTO test_table VALUES (1, 'Before')"));

  Timestamp time = ASSERT_RESULT(GetCurrentTime());
  LOG(INFO) << "Time noted to to restore the database: " << time;

  LOG(INFO) << "Alter table and set not null";
  ASSERT_OK(conn.Execute("ALTER TABLE test_table ALTER COLUMN value SET NOT NULL"));

  LOG(INFO) << "Insert null value in the not null column and assert failure";
  auto insert_res = conn.Execute("INSERT INTO test_table VALUES (2)");
  ASSERT_FALSE(insert_res.ok());
  ASSERT_STR_CONTAINS(insert_res.ToString(), "violates not-null constraint");

  LOG(INFO) << "Perform a Restore to the time noted above";
  ASSERT_OK(RestoreSnapshotSchedule(schedule_id, time));
  conn = ASSERT_RESULT(ConnectToRestoredDb());

  LOG(INFO) << "Insert rows with null values and verify it goes through successfully";
  // There might be a transient period of time when constraint exists since
  // relcache is refreshed after a cycle of heartbeats.
  std::string query = "INSERT INTO test_table VALUES (2)";
  ASSERT_OK(WaitForInsertQueryToSucceed(query, &conn));

  auto res3 = ASSERT_RESULT(conn.FetchRow<std::optional<std::string>>(
      "SELECT value FROM test_table where key=2"));
  ASSERT_EQ(res3, std::nullopt);
}

TEST_P(YbAdminSnapshotScheduleTestWithYsqlColocationRestoreParam, PgsqlDropNotNull) {
  auto schedule_id = ASSERT_RESULT(PreparePgWithColocatedParam());
  auto conn = ASSERT_RESULT(PgConnect(client::kTableName.namespace_name()));

  LOG(INFO) << "Create a table with not null clause and insert data";
  ASSERT_OK(conn.Execute(
      "CREATE TABLE test_table (key INT PRIMARY KEY, value TEXT NOT NULL)"));
  ASSERT_OK(conn.Execute("INSERT INTO test_table VALUES (1, 'Before')"));

  LOG(INFO) << "Verify failure on null insertion";
  auto insert_res = conn.Execute("INSERT INTO test_table VALUES (2)");
  ASSERT_FALSE(insert_res.ok());
  ASSERT_STR_CONTAINS(insert_res.ToString(), "violates not-null constraint");

  Timestamp time = ASSERT_RESULT(GetCurrentTime());
  LOG(INFO) << "Time noted to to restore the database: " << time;

  LOG(INFO) << "Alter table and drop not null clause";
  ASSERT_OK(conn.Execute("ALTER TABLE test_table ALTER COLUMN value DROP NOT NULL"));

  LOG(INFO) << "Insert null values and verify success";
  ASSERT_OK(conn.Execute("INSERT INTO test_table VALUES (2)"));

  LOG(INFO) << "Perform a Restore to the time noted above";
  ASSERT_OK(RestoreSnapshotSchedule(schedule_id, time));
  conn = ASSERT_RESULT(ConnectToRestoredDb());

  LOG(INFO) << "Verify failure on null insertion since the drop is restored via PITR";
  // There might be a transient period of time when constraint does not exist
  // since relcache is refreshed after a cycle of heartbeats.
  std::string query_template = "INSERT INTO test_table VALUES ($0)";
  ASSERT_OK(WaitForInsertQueryToStopWorking(query_template, &conn, 3));
}

TEST_P(YbAdminSnapshotScheduleTestWithYsqlColocationRestoreParam, PgsqlAlterTableAddPK) {
  auto schedule_id = ASSERT_RESULT(PreparePgWithColocatedParam());
  auto conn = ASSERT_RESULT(PgConnect(client::kTableName.namespace_name()));

  ExecBeforeRestoreTS = [&conn](const std::string& prefix, const std::string& option) {
    const auto table_name = prefix + "_table";

    LOG(INFO) << "Create a table and insert data";
    ASSERT_OK(conn.ExecuteFormat("CREATE TABLE $0 (key INT, value TEXT) $1", table_name, option));
    ASSERT_OK(conn.ExecuteFormat("INSERT INTO $0 VALUES (1, 'BeforePK')", table_name));
  };

  ExecAfterRestoreTS = [&conn](const std::string& prefix, const std::string& option) {
    const auto table_name = prefix + "_table";

    LOG(INFO) << "Alter the table and add primary key constraint";
    ASSERT_OK(conn.ExecuteFormat("ALTER TABLE $0 ADD PRIMARY KEY (key)", table_name));

    LOG(INFO) << "Verify Primary key constraint added";
    auto insert_res = conn.ExecuteFormat(
        "INSERT INTO $0(key, value) VALUES (1, 'AfterPK')", table_name);
    ASSERT_FALSE(insert_res.ok());
    ASSERT_STR_CONTAINS(insert_res.ToString(), "violates unique constraint");

    insert_res = conn.ExecuteFormat("INSERT INTO $0(value) VALUES ('DuringPK')", table_name);
    ASSERT_FALSE(insert_res.ok());
    ASSERT_STR_CONTAINS(insert_res.ToString(), "violates not-null constraint");
  };

  CheckAfterPITR = [this](const std::string& prefix, const std::string& option) {
    auto conn = ASSERT_RESULT(ConnectToRestoredDb());
    const auto table_name = prefix + "_table";

    LOG(INFO) << "Verify primary key constraint no longer exists";
    LOG(INFO) << "Insert a row with key=1 and verify that it succeeds";
    // There might be a transient period of time when constraint exists since
    // relcache is refreshed after a cycle of heartbeats.
    const auto query = Format("INSERT INTO $0 VALUES (1, 'AfterPKRemoval')", table_name);
    ASSERT_OK(WaitForInsertQueryToSucceed(query, &conn));

    // We should now be able to insert a null as well.
    ASSERT_OK(conn.ExecuteFormat("INSERT INTO $0(value) VALUES ('AfterPITR')", table_name));
  };

  RunTestWithColocatedParam(schedule_id);
}

TEST_P(YbAdminSnapshotScheduleTestWithYsqlColocationRestoreParam, PgsqlAlterTableAddFK) {
  auto schedule_id = ASSERT_RESULT(PreparePgWithColocatedParam());
  auto conn = ASSERT_RESULT(PgConnect(client::kTableName.namespace_name()));

  ExecBeforeRestoreTS = [&conn](const std::string& prefix, const std::string& option) {
    const auto table_name = prefix + "_table";
    const auto table_name_2 = prefix + "_table_2";

    LOG(INFO) << "Create tables and insert data";
    ASSERT_OK(conn.ExecuteFormat("CREATE TABLE $0 (key INT PRIMARY KEY, value TEXT) $1",
        table_name, option));
    ASSERT_OK(conn.ExecuteFormat("INSERT INTO $0 VALUES (1, 'BeforeFK')", table_name));
    ASSERT_OK(conn.ExecuteFormat("CREATE TABLE $0 (key_id1 INT PRIMARY KEY, key_id2 INT) $1",
        table_name_2, option));
  };

  ExecAfterRestoreTS = [&conn](const std::string& prefix, const std::string& option) {
    const auto table_name = prefix + "_table";
    const auto table_name_2 = prefix + "_table_2";

    LOG(INFO) << "Alter table 2 and add foreign key constraint";
    ASSERT_OK(conn.ExecuteFormat("ALTER TABLE $0 ADD CONSTRAINT fk2 "
        "FOREIGN KEY (key_id2) REFERENCES $1(key)", table_name_2, table_name));
    LOG(INFO) << "Verify that foreign key is in effect";
    auto insert_res = conn.ExecuteFormat("INSERT INTO $0 VALUES (1, 2)", table_name_2);
    ASSERT_FALSE(insert_res.ok());
    ASSERT_STR_CONTAINS(insert_res.ToString(), "violates foreign key constraint");
  };

  CheckAfterPITR = [this](const std::string& prefix, const std::string& option) {
    auto conn = ASSERT_RESULT(ConnectToRestoredDb());
    const auto table_name = prefix + "_table";
    const auto table_name_2 = prefix + "_table_2";

    LOG(INFO) << "Verify foreign key no longer exists post PITR";
    // There might be a transient period of time when constraint exists since
    // relcache is refreshed after a cycle of heartbeats.
    const auto query = Format("INSERT INTO $0 VALUES (1, 2)", table_name_2);
    ASSERT_OK(WaitForInsertQueryToSucceed(query, &conn));

    // We should now be able to drop the table.
    ASSERT_OK(conn.ExecuteFormat("DROP TABLE $0", table_name));
  };

  RunTestWithColocatedParam(schedule_id);
}

TEST_P(YbAdminSnapshotScheduleTestWithYsqlColocationRestoreParam, PgsqlAlterTableSetOwner) {
  auto schedule_id = ASSERT_RESULT(PreparePgWithColocatedParam());
  auto conn = ASSERT_RESULT(PgConnect(client::kTableName.namespace_name()));

  LOG(INFO) << "Create user user1";
  ASSERT_OK(conn.Execute("CREATE USER user1"));

  LOG(INFO) << "Create user user2";
  ASSERT_OK(conn.Execute("CREATE USER user2"));

  ASSERT_OK(conn.Execute("GRANT CREATE ON SCHEMA public TO user1"));

  LOG(INFO) << "Set Session authorization to user1";
  ASSERT_OK(conn.Execute("SET SESSION AUTHORIZATION user1"));

  LOG(INFO) << "Create table with user1 as the owner";
  ASSERT_OK(conn.Execute(
      "CREATE TABLE test_table (key INT PRIMARY KEY, value TEXT)"));

  Timestamp time = ASSERT_RESULT(GetCurrentTime());
  LOG(INFO) << "Time noted to to restore the database: " << time;

  LOG(INFO) << "Set session authorization to super user";
  ASSERT_OK(conn.Execute("SET SESSION AUTHORIZATION yugabyte"));

  LOG(INFO) << "Alter table and set owner of the table to user2";
  ASSERT_OK(conn.Execute("ALTER TABLE test_table OWNER TO user2"));

  LOG(INFO) << "Set session authorization to user2";
  ASSERT_OK(conn.Execute("SET SESSION AUTHORIZATION user2"));

  LOG(INFO) << "Verify user session is set correctly";
  ASSERT_OK(conn.Execute("ALTER TABLE test_table RENAME key TO key_new"));

  LOG(INFO) << "Perform a Restore to the time noted above";
  ASSERT_OK(RestoreSnapshotSchedule(schedule_id, time));
  conn = ASSERT_RESULT(ConnectToRestoredDb());

  // Wait for the tservers to refresh their cache.
  // We wait for 4 cycles of Heartbeats.
  SleepFor(MonoDelta::FromSeconds(2 * kTimeMultiplier));

  LOG(INFO) << "Set session authorization to user2";
  ASSERT_OK(conn.Execute("SET SESSION AUTHORIZATION user2"));

  LOG(INFO) << "Verify user2 is no longer the owner of the table post PITR and "
               "is unable to perform writes on the table";
  ASSERT_NOK(conn.Execute("ALTER TABLE test_table RENAME key TO key_new2"));

  LOG(INFO) << "Set session authorization to user1";
  ASSERT_OK(conn.Execute("SET SESSION AUTHORIZATION user1"));

  LOG(INFO) << "Verify user1 is able to perform write operations on the table ";
  ASSERT_OK(conn.Execute("ALTER TABLE test_table RENAME key TO key_new3"));
}

TEST_P(YbAdminSnapshotScheduleTestWithYsqlColocationRestoreParam, PgsqlTestTruncate) {
  auto schedule_id = ASSERT_RESULT(PreparePgWithColocatedParam());
  auto conn = ASSERT_RESULT(PgConnect(client::kTableName.namespace_name()));

  ExecBeforeRestoreTS = [&conn](const std::string& prefix, const std::string& option) {
    const auto table_name = prefix + "_table";
    const auto table_idx_name = prefix + "_index";
    LOG(INFO) << "Create a table, an index and insert data";
    ASSERT_OK(conn.ExecuteFormat("CREATE TABLE $0 (key INT PRIMARY KEY, value TEXT) $1",
        table_name, option));
    ASSERT_OK(conn.ExecuteFormat("CREATE INDEX $0 ON $1 (value)", table_idx_name, table_name));
    ASSERT_OK(conn.ExecuteFormat("INSERT INTO $0 VALUES (1, 'before')", table_name));
  };

  ExecAfterRestoreTS = [&conn](const std::string& prefix, const std::string& option) {
    const auto table_name = prefix + "_table";

    LOG(INFO) << "Perform a truncate operation on the table";

    ASSERT_OK(conn.ExecuteFormat("TRUNCATE $0", table_name));
    // Verify table data.
    auto rows = ASSERT_RESULT((conn.FetchRows<int32_t, std::string>(Format(
        "SELECT * FROM $0", table_name))));
    ASSERT_TRUE(rows.empty());
    // Verify that we can insert data into the table.
    ASSERT_OK(conn.ExecuteFormat("INSERT INTO $0 VALUES (2, 'after')", table_name));
  };

  CheckAfterPITR = [this](const std::string& prefix, const std::string& option) {
    auto conn = ASSERT_RESULT(ConnectToRestoredDb());
    const auto table_name = prefix + "_table";

    LOG(INFO) << "Select data from the table after restore";
    const auto query = Format("SELECT value FROM $0", table_name);
    // There might be a transient period when we get stale data before
    // the new catalog version gets propagated to all tservers via heartbeats.
    ASSERT_OK(WaitForSelectQueryToMatchExpectation(query, "before", &conn));

    // Verify table data.
    auto row = ASSERT_RESULT((conn.FetchRow<int32_t, std::string>(
        Format("SELECT * FROM $0", table_name))));
    ASSERT_EQ(row, (decltype(row){1, "before"}));
    // Verify index.
    row = ASSERT_RESULT((conn.FetchRow<int32_t, std::string>(Format(
        "SELECT * FROM $0 WHERE value='before'", table_name))));
    ASSERT_EQ(row, (decltype(row){1, "before"}));
  };

  RunTestWithColocatedParam(schedule_id);
}

TEST_P(YbAdminSnapshotScheduleTestWithYsqlColocationRestoreParam, PgsqlAlterTableWithRewrite) {
  auto schedule_id = ASSERT_RESULT(PreparePgWithColocatedParam());
  auto conn = ASSERT_RESULT(PgConnect(client::kTableName.namespace_name()));

  ExecBeforeRestoreTS = [&conn](const std::string& prefix, const std::string& option) {
    const auto table_name = prefix + "_table";
    const auto table_idx_name = prefix + "_index";
    LOG(INFO) << "Create a table, an index and insert data";
    ASSERT_OK(conn.ExecuteFormat("CREATE TABLE $0 (key INT PRIMARY KEY, value TEXT) $1",
        table_name, option));
    ASSERT_OK(conn.ExecuteFormat("CREATE INDEX $0 ON $1 (value)", table_idx_name, table_name));
    ASSERT_OK(conn.ExecuteFormat("INSERT INTO $0 VALUES (1, 'before')", table_name));
  };

  ExecAfterRestoreTS = [&conn](const std::string& prefix, const std::string& option) {
    const auto table_name = prefix + "_table";

    LOG(INFO) << "Perform some table rewrite operations on the table";
    ASSERT_OK(conn.ExecuteFormat("ALTER TABLE $0 DROP CONSTRAINT $0_pkey", table_name));
    ASSERT_OK(conn.ExecuteFormat(
        "ALTER TABLE $0 ADD COLUMN newcol INT PRIMARY KEY DEFAULT 2", table_name));
    ASSERT_OK(conn.ExecuteFormat(
        "ALTER TABLE $0 ALTER COLUMN value TYPE int USING length(value)", table_name));
    // Verify that we can't insert duplicate values into the pkey column (newcol).
    auto res = conn.ExecuteFormat("INSERT INTO $0 VALUES (2)", table_name);
    ASSERT_FALSE(res.ok());
    ASSERT_STR_CONTAINS(res.ToString(), "violates unique constraint");
    // Verify table data.
    auto row = ASSERT_RESULT((conn.FetchRow<int32_t, int32_t, int32_t>(Format(
        "SELECT * FROM $0", table_name))));
    ASSERT_EQ(row, (decltype(row){1, 6, 2}));
    // Verify that we can insert data into the table.
    ASSERT_OK(conn.ExecuteFormat("INSERT INTO $0 VALUES (1, 7, 3)", table_name));
  };

  CheckAfterPITR = [this](const std::string& prefix, const std::string& option) {
    auto conn = ASSERT_RESULT(ConnectToRestoredDb());
    const auto table_name = prefix + "_table";

    LOG(INFO) << "Select data from the table after restore";
    const auto query = Format("SELECT value FROM $0", table_name);
    // There might be a transient period when we get stale data before
    // the new catalog version gets propagated to all tservers via heartbeats.
    ASSERT_OK(WaitForSelectQueryToMatchExpectation(query, "before", &conn));

    // Verify table data.
    auto row = ASSERT_RESULT((conn.FetchRow<int32_t, std::string>(
        Format("SELECT * FROM $0", table_name))));
    ASSERT_EQ(row, (decltype(row){1, "before"}));
    // Verify index.
    row = ASSERT_RESULT((conn.FetchRow<int32_t, std::string>(Format(
        "SELECT * FROM $0 WHERE value='before'", table_name))));
    ASSERT_EQ(row, (decltype(row){1, "before"}));
    // Verify that we can't insert duplicate values into the pkey column (key).
    auto res = conn.ExecuteFormat("INSERT INTO $0 VALUES (1)", table_name);
    ASSERT_FALSE(res.ok());
    ASSERT_STR_CONTAINS(res.ToString(), "violates unique constraint");
  };

  RunTestWithColocatedParam(schedule_id);
}

TEST_P(YbAdminSnapshotScheduleTestWithYsqlColocationRestoreParam, PgsqlAddUniqueConstraint) {
  auto schedule_id = ASSERT_RESULT(PreparePgWithColocatedParam());
  auto conn = ASSERT_RESULT(PgConnect(client::kTableName.namespace_name()));

  ExecBeforeRestoreTS = [&conn](const std::string& prefix, const std::string& option) {
    const auto table_name = prefix + "_table";

    LOG(INFO) << "Create a table and insert data";
    ASSERT_OK(conn.ExecuteFormat("CREATE TABLE $0 (key INT, value TEXT) $1", table_name, option));
    ASSERT_OK(conn.ExecuteFormat("INSERT INTO $0 VALUES (1, 'ABC')", table_name));
  };

  ExecAfterRestoreTS = [&conn](const std::string& prefix, const std::string& option) {
    const auto table_name = prefix + "_table";
    const auto constraint_name = prefix + "_uniquecst";

    LOG(INFO) << "Alter the table add unique constraint";
    ASSERT_OK(conn.ExecuteFormat(
        "ALTER TABLE $0 ADD CONSTRAINT $1 UNIQUE (value)", table_name, constraint_name));

    LOG(INFO) << "Verify unique constraint added";
    auto insert_res = conn.ExecuteFormat("INSERT INTO $0 VALUES (2, 'ABC')", table_name);
    ASSERT_FALSE(insert_res.ok());
    ASSERT_STR_CONTAINS(insert_res.ToString(), "violates unique constraint");
  };

  CheckAfterPITR = [this](const std::string& prefix, const std::string& option) {
    auto conn = ASSERT_RESULT(ConnectToRestoredDb());
    const auto table_name = prefix + "_table";

    LOG(INFO) << "Verify unique constraint is no longer present";
    // There might be a transient period of time when constraint exists since
    // relcache is refreshed after a cycle of heartbeats.
    const auto query = Format("INSERT INTO $0 VALUES (2, 'ABC')", table_name);
    ASSERT_OK(WaitForInsertQueryToSucceed(query, &conn));
  };

  RunTestWithColocatedParam(schedule_id);
}

TEST_P(YbAdminSnapshotScheduleTestWithYsqlColocationRestoreParam, PgsqlDropUniqueConstraint) {
  auto schedule_id = ASSERT_RESULT(PreparePgWithColocatedParam());
  auto conn = ASSERT_RESULT(PgConnect(client::kTableName.namespace_name()));

  ExecBeforeRestoreTS = [&conn](const std::string& prefix, const std::string& option) {
    const auto table_name = prefix + "_table";
    const auto constraint_name = prefix + "_uniquecst";

    LOG(INFO) << "Create a table and insert data";
    ASSERT_OK(conn.ExecuteFormat("CREATE TABLE $0 (key INT, value TEXT) $1", table_name, option));
    ASSERT_OK(conn.ExecuteFormat("INSERT INTO $0 VALUES (1, 'ABC')", table_name));

    LOG(INFO) << "Add unique constraint to the table";
    ASSERT_OK(conn.ExecuteFormat(
        "ALTER TABLE $0 ADD CONSTRAINT $1 UNIQUE (value)", table_name, constraint_name));

    LOG(INFO) << "Verify unique constraint added";
    auto insert_res = conn.ExecuteFormat("INSERT INTO $0 VALUES (2, 'ABC')", table_name);
    ASSERT_FALSE(insert_res.ok());
    ASSERT_STR_CONTAINS(insert_res.ToString(), "violates unique constraint");
  };

  ExecAfterRestoreTS = [&conn](const std::string& prefix, const std::string& option) {
    const auto table_name = prefix + "_table";
    const auto constraint_name = prefix + "_uniquecst";

    LOG(INFO) << "Drop unique constraint";
    ASSERT_OK(conn.ExecuteFormat(
        "ALTER TABLE $0 DROP CONSTRAINT $1", table_name, constraint_name));

    LOG(INFO) << "Verify unique constraint is dropped";
    ASSERT_OK(conn.ExecuteFormat("INSERT INTO $0 VALUES (2, 'ABC')", table_name));
  };

  CheckAfterPITR = [this](const std::string& prefix, const std::string& option) {
    auto conn = ASSERT_RESULT(ConnectToRestoredDb());
    const auto table_name = prefix + "_table";

    LOG(INFO) << "Verify that the unique constraint is present and drop is restored";
    // There might be a transient period of time when constraint does not exist
    // since relcache is refreshed after a cycle of heartbeats.
    const auto query_template = Format("INSERT INTO $0 VALUES ($$0, 'ABC')", table_name);
    ASSERT_OK(WaitForInsertQueryToStopWorking(query_template, &conn, 3));

    LOG(INFO) << "Verify that insertion of a row satisfying the unique constraint works";
    ASSERT_OK(conn.ExecuteFormat("INSERT INTO $0 VALUES (3, 'DEF')", table_name));

    LOG(INFO) << "Verify that the row with key=2 is no longer present after restore";
    ASSERT_NOK(conn.FetchRow<std::string>(Format("SELECT * FROM $0 where key=2", table_name)));
  };

  RunTestWithColocatedParam(schedule_id);
}

TEST_P(YbAdminSnapshotScheduleTestWithYsqlColocationRestoreParam, PgsqlAddCheckConstraint) {
  auto schedule_id = ASSERT_RESULT(PreparePgWithColocatedParam());
  auto conn = ASSERT_RESULT(PgConnect(client::kTableName.namespace_name()));

  LOG(INFO) << "Create table and insert data";
  ASSERT_OK(conn.Execute(
      "CREATE TABLE test_table (key INT, value TEXT)"));
  ASSERT_OK(conn.Execute("INSERT INTO test_table VALUES (150, 'ABC')"));

  Timestamp time = ASSERT_RESULT(GetCurrentTime());
  LOG(INFO) << "Time noted to to restore the database: " << time;

  LOG(INFO) << "Alter table and add check constraint";
  ASSERT_OK(conn.Execute("ALTER TABLE test_table ADD CONSTRAINT check_1 CHECK (key > 100)"));

  LOG(INFO) << "Verify Check constraint added";
  auto insert_res = conn.Execute("INSERT INTO test_table VALUES (2, 'XYZ')");
  ASSERT_FALSE(insert_res.ok());
  ASSERT_STR_CONTAINS(insert_res.ToString(), "violates check constraint");

  LOG(INFO) << "Perform a Restore to the time noted above";
  ASSERT_OK(RestoreSnapshotSchedule(schedule_id, time));
  conn = ASSERT_RESULT(ConnectToRestoredDb());

  LOG(INFO) << "Verify check constraint is removed post PITR";
  // There might be a transient period of time when constraint exists since
  // relcache is refreshed after a cycle of heartbeats.
  std::string query = "INSERT INTO test_table VALUES (2, 'PQR')";
  ASSERT_OK(WaitForInsertQueryToSucceed(query, &conn));
}

TEST_P(YbAdminSnapshotScheduleTestWithYsqlColocationRestoreParam, PgsqlDropCheckConstraint) {
  auto schedule_id = ASSERT_RESULT(PreparePgWithColocatedParam());
  auto conn = ASSERT_RESULT(PgConnect(client::kTableName.namespace_name()));

  LOG(INFO) << "Create table and insert data";
  ASSERT_OK(conn.Execute(
      "CREATE TABLE test_table (key INT, value TEXT, CONSTRAINT con1 CHECK (key > 1000))"));
  ASSERT_OK(conn.Execute("INSERT INTO test_table VALUES (1001, 'WithCon1')"));

  Timestamp time = ASSERT_RESULT(GetCurrentTime());
  LOG(INFO) << "Time noted to to restore the database: " << time;

  LOG(INFO) << "Alter table and drop the check constraint";
  ASSERT_OK(conn.Execute("ALTER TABLE test_table DROP CONSTRAINT con1"));

  LOG(INFO) << "Verify check constraint is dropped";
  ASSERT_OK(conn.Execute("INSERT INTO test_table VALUES (2, 'Constraint_Dropped')"));

  LOG(INFO) << "Perform a Restore to the time noted above";
  ASSERT_OK(RestoreSnapshotSchedule(schedule_id, time));
  conn = ASSERT_RESULT(ConnectToRestoredDb());

  LOG(INFO) << "Verify drop constraint is undone post PITR";
  // There might be a transient period of time when constraint does not exist
  // since relcache is refreshed after a cycle of heartbeats.
  std::string query_template = "INSERT INTO test_table VALUES ($0, 'With_Constraint')";
  ASSERT_OK(WaitForInsertQueryToStopWorking(query_template, &conn, 3));

  LOG(INFO) << "Verify insertion of a row satisfying the constraint post restore";
  ASSERT_OK(conn.Execute("INSERT INTO test_table VALUES (1002, 'After_PITR')"));

  LOG(INFO) << "Verify that the row with key=2 is no longer present after restore";
  auto result_status = conn.FetchRow<std::string>("SELECT * FROM test_table where key=2");
  ASSERT_FALSE(result_status.ok());
}

TEST_P(YbAdminSnapshotScheduleTestWithYsqlColocationRestoreParam, PgsqlSequenceUndoDeletedData) {
  auto schedule_id = ASSERT_RESULT(PreparePgWithColocatedParam());
  auto conn = ASSERT_RESULT(PgConnect(client::kTableName.namespace_name()));

  LOG(INFO) << "Create table 'test_table'";
  ASSERT_OK(conn.Execute("CREATE TABLE test_table (key INT PRIMARY KEY, value INT)"));
  LOG(INFO) << "Create Sequence 'value_data'";
  ASSERT_OK(conn.Execute("CREATE SEQUENCE value_data INCREMENT 5 OWNED BY test_table.value"));
  LOG(INFO) << "Insert some rows to 'test_table'";
  ASSERT_OK(conn.Execute("INSERT INTO test_table VALUES (1, nextval('value_data'))"));
  ASSERT_OK(conn.Execute("INSERT INTO test_table VALUES (2, nextval('value_data'))"));
  ASSERT_OK(conn.Execute("INSERT INTO test_table VALUES (3, nextval('value_data'))"));
  LOG(INFO) << "Reading Rows";
  auto res = ASSERT_RESULT(conn.FetchRow<int32_t>("SELECT value FROM test_table where key=3"));
  LOG(INFO) << "Select result " << res;
  ASSERT_EQ(res, 11);

  Timestamp time = ASSERT_RESULT(GetCurrentTime());

  LOG(INFO) << "Time to restore back " << time;
  LOG(INFO) << "Deleting last row";
  ASSERT_OK(conn.Execute("DELETE FROM test_table where key=3"));

  auto restore_status = RestoreSnapshotSchedule(schedule_id, time);
  ASSERT_OK(restore_status);

  conn = ASSERT_RESULT(ConnectToRestoredDb());

  LOG(INFO) << "Select data from 'test_table' after restore";
  res = ASSERT_RESULT(conn.FetchRow<int32_t>("SELECT value FROM test_table where key=3"));
  LOG(INFO) << "Select result " << res;
  ASSERT_EQ(res, 11);
  LOG(INFO) << "Insert a row into 'test_table' and validate";
  ASSERT_OK(conn.Execute("INSERT INTO test_table VALUES (4, nextval('value_data'))"));
  res = ASSERT_RESULT(conn.FetchRow<int32_t>("SELECT value FROM test_table where key=4"));
  LOG(INFO) << "Select result " << res;
  ASSERT_EQ(res, 16);
}

TEST_P(YbAdminSnapshotScheduleTestWithYsqlColocationRestoreParam, PgsqlSequenceUndoInsertedData) {
  auto schedule_id = ASSERT_RESULT(PreparePgWithColocatedParam());
  auto conn = ASSERT_RESULT(PgConnect(client::kTableName.namespace_name()));

  LOG(INFO) << "Create table 'test_table'";
  ASSERT_OK(conn.Execute("CREATE TABLE test_table (key INT PRIMARY KEY, value INT UNIQUE)"));
  LOG(INFO) << "Create Sequence 'value_data'";
  ASSERT_OK(conn.Execute("CREATE SEQUENCE value_data INCREMENT 5 OWNED BY test_table.value"));
  LOG(INFO) << "Insert some rows to 'test_table'";
  ASSERT_OK(conn.Execute("INSERT INTO test_table VALUES (1, nextval('value_data'))"));
  ASSERT_OK(conn.Execute("INSERT INTO test_table VALUES (2, nextval('value_data'))"));
  ASSERT_OK(conn.Execute("INSERT INTO test_table VALUES (3, nextval('value_data'))"));
  LOG(INFO) << "Reading Rows";
  auto res = ASSERT_RESULT(conn.FetchRow<int32_t>("SELECT value FROM test_table where key=3"));
  LOG(INFO) << "Select result " << res;
  ASSERT_EQ(res, 11);

  Timestamp time = ASSERT_RESULT(GetCurrentTime());

  LOG(INFO) << "Time to restore back " << time;
  LOG(INFO) << "Inserting new row in 'test_table'";
  ASSERT_OK(conn.Execute("INSERT INTO test_table VALUES (4, nextval('value_data'))"));
  LOG(INFO) << "Reading Rows from 'test_table'";
  res = ASSERT_RESULT(conn.FetchRow<int32_t>("SELECT value FROM test_table where key=4"));
  LOG(INFO) << "Select result " << res;
  ASSERT_EQ(res, 16);

  auto restore_status = RestoreSnapshotSchedule(schedule_id, time);
  ASSERT_OK(restore_status);

  conn = ASSERT_RESULT(ConnectToRestoredDb());
  LOG(INFO) << "Select row from 'test_table' after restore";
  auto result_status = conn.FetchRow<int32_t>("SELECT value FROM test_table where key=4");
  ASSERT_EQ(result_status.ok(), false);

  res = ASSERT_RESULT(conn.FetchRow<int32_t>("SELECT value FROM test_table where key=3"));
  LOG(INFO) << "Select result " << res;
  ASSERT_EQ(res, 11);
  LOG(INFO) << "Insert a row into 'test_table' and validate 'value_data' provides a unique value";
  ASSERT_OK(conn.Execute("INSERT INTO test_table VALUES (4, nextval('value_data'))"));
}

TEST_P(YbAdminSnapshotScheduleTestWithYsqlColocationRestoreParam, PgsqlSequenceUndoCreateSequence) {
  auto schedule_id = ASSERT_RESULT(PreparePgWithColocatedParam());
  auto conn = ASSERT_RESULT(PgConnect(client::kTableName.namespace_name()));

  ExecBeforeRestoreTS = [&conn](const std::string& prefix, const std::string& option) {
    const auto table_name = prefix + "_table";

    LOG(INFO) << Format("Create table $0", table_name);
    ASSERT_OK(conn.ExecuteFormat("CREATE TABLE $0 (key INT PRIMARY KEY, value INT) $1",
        table_name, option));
    ASSERT_OK(conn.ExecuteFormat("INSERT INTO $0 VALUES (1, 45)", table_name));
  };

  ExecAfterRestoreTS = [&conn](const std::string& prefix, const std::string& option) {
    const auto table_name = prefix + "_table";
    const auto sequence_name = prefix + "_value_seq";

    LOG(INFO) << "Create sequence " << sequence_name;
    ASSERT_OK(conn.ExecuteFormat(
        "CREATE SEQUENCE $0 INCREMENT 5 OWNED BY $1.value", sequence_name, table_name));
    ASSERT_OK(conn.ExecuteFormat(
        "INSERT INTO $0 VALUES (2, nextval('$1'))", table_name, sequence_name));
  };

  CheckAfterPITR = [this](const std::string& prefix, const std::string& option) {
    auto conn = ASSERT_RESULT(ConnectToRestoredDb());
    const auto table_name = prefix + "_table";
    const auto sequence_name = prefix + "_value_seq";

    const auto insert_query =
        "INSERT INTO " + table_name + " VALUES ($0, nextval('" + sequence_name + "'))";
    LOG(INFO) << "Insert query " << insert_query;
    // After dropping the sequence, we increment the catalog version to let postgres and tservers
    // refresh their catalog cache. Before the refresh gets done, we can still see the sequence.
    // So WaitForInsertQueryToStopWorking starts with 3 to avoid potential PRIMARY KEY violation.
    ASSERT_OK(WaitForInsertQueryToStopWorking(insert_query, &conn, 3));

    auto res = ASSERT_RESULT(conn.FetchRow<int32_t>(Format(
        "SELECT value FROM $0 where key=1", table_name)));
    ASSERT_EQ(res, 45);

    // Ensure that you are able to create sequences post restore.
    LOG(INFO) << "Create sequence " << sequence_name;
    ASSERT_OK(conn.ExecuteFormat(
        "CREATE SEQUENCE $0 INCREMENT 5 OWNED BY $1.value", sequence_name, table_name));
    ASSERT_OK(conn.ExecuteFormat(
        "INSERT INTO $0 VALUES (2, nextval('$1'))", table_name, sequence_name));
  };

  RunTestWithColocatedParam(schedule_id);
}

TEST_P(YbAdminSnapshotScheduleTestWithYsqlColocationRestoreParam, PgsqlSequenceUndoDropSequence) {
  auto schedule_id = ASSERT_RESULT(PreparePgWithColocatedParam());
  auto conn = ASSERT_RESULT(PgConnect(client::kTableName.namespace_name()));

  ExecBeforeRestoreTS = [&conn](const std::string& prefix, const std::string& option) {
    const auto table_name = prefix + "_table";

    LOG(INFO) << "Create table " << table_name;
    ASSERT_OK(conn.ExecuteFormat("CREATE TABLE $0 (key SERIAL, value TEXT) $1",
        table_name, option));
    ASSERT_OK(conn.ExecuteFormat("INSERT INTO $0 (value) values ('before')", table_name));
  };

  ExecAfterRestoreTS = [&conn](const std::string& prefix, const std::string& option) {
    const auto table_name = prefix + "_table";

    LOG(INFO) << "Drop table " << table_name;
    ASSERT_OK(conn.ExecuteFormat("DROP TABLE $0", table_name));
  };

  CheckAfterPITR = [this](const std::string& prefix, const std::string& option) {
    auto conn = ASSERT_RESULT(ConnectToRestoredDb());
    const auto table_name = prefix + "_table";
    const auto new_table_name = prefix + "_table_new";

    auto res = ASSERT_RESULT(conn.FetchRow<std::string>(Format(
        "SELECT value FROM $0 where key=1", table_name)));
    ASSERT_EQ(res, "before");
    ASSERT_OK(conn.ExecuteFormat("INSERT INTO $0 (value) values ('after')", table_name));

    // Verify that we are able to create more sequences post restore.
    LOG(INFO) << "Create table " << new_table_name;
    ASSERT_OK(conn.ExecuteFormat("CREATE TABLE $0 (key SERIAL, value TEXT) $1",
        new_table_name, option));
    ASSERT_OK(conn.ExecuteFormat("INSERT INTO $0 (value) values ('before')", new_table_name));
  };

  RunTestWithColocatedParam(schedule_id);
}

TEST_P(
    YbAdminSnapshotScheduleTestWithYsqlColocationRestoreParam,
    RestoreWithDropMaterializedViewAndDropColumn) {
  // Test restoring to before a drop materialized view and drop column (regression test for #23740).
  auto schedule_id = ASSERT_RESULT(PreparePgWithColocatedParam());
  auto conn = ASSERT_RESULT(PgConnect(client::kTableName.namespace_name()));

  ASSERT_OK(conn.Execute(
      "CREATE TABLE test_table(id int, name text, age int, description text, place text, "
      "salary int, primary key(id ASC));"));
  ASSERT_OK(conn.Execute("CREATE MATERIALIZED VIEW mat_view as SELECT * FROM test_table"));
  auto t1 = ASSERT_RESULT(GetCurrentTime());
  ASSERT_OK(conn.Execute("DROP MATERIALIZED VIEW mat_view"));
  ASSERT_OK(conn.Execute("ALTER TABLE test_table DROP COLUMN salary"));
  ASSERT_OK(conn.Execute("CREATE MATERIALIZED VIEW mat_view as SELECT * FROM test_table"));
  ASSERT_OK(RestoreSnapshotSchedule(schedule_id, t1));
  conn = ASSERT_RESULT(ConnectToRestoredDb());
}

TEST_P(
    YbAdminSnapshotScheduleTestWithYsqlColocationRestoreParam, PgsqlSequenceVerifyPartialRestore) {
  auto schedule_id = ASSERT_RESULT(PreparePgWithColocatedParam());
  auto conn = ASSERT_RESULT(PgConnect(client::kTableName.namespace_name()));
  // Connection to yugabyte database.
  auto conn_yugabyte = ASSERT_RESULT(PgConnect());

  ExecBeforeRestoreTS =
      [&conn, &conn_yugabyte](const std::string& prefix, const std::string& option) {
        const auto table_name = prefix + "_table";
        const auto table_name_2 = prefix + "_table_2";

        LOG(INFO) << Format("Create table 'demo.$0'", table_name);
        ASSERT_OK(conn.ExecuteFormat("CREATE TABLE $0 (key SERIAL, value TEXT) $1",
            table_name, option));
        ASSERT_OK(conn.ExecuteFormat("INSERT INTO $0 (value) values ('before')", table_name));

        LOG(INFO) << Format("Create table 'yugabyte.$0'", table_name);
        ASSERT_OK(conn_yugabyte.ExecuteFormat(
            "CREATE TABLE $0 (key SERIAL, value TEXT) $1", table_name, option));
        ASSERT_OK(conn_yugabyte.ExecuteFormat(
            "INSERT INTO $0 (value) values ('before')", table_name));

        LOG(INFO) << Format("Create table 'demo.$0'", table_name_2);
        ASSERT_OK(conn.ExecuteFormat("CREATE TABLE $0 (key SERIAL, value TEXT) $1",
            table_name_2, option));
        ASSERT_OK(conn.ExecuteFormat("INSERT INTO $0 (value) values ('before')", table_name_2));

        LOG(INFO) << Format("Create table 'yugabyte.$0'", table_name_2);
        ASSERT_OK(conn_yugabyte.ExecuteFormat(
            "CREATE TABLE $0 (key SERIAL, value TEXT) $1", table_name_2, option));
        ASSERT_OK(conn_yugabyte.ExecuteFormat(
            "INSERT INTO $0 (value) values ('before')", table_name_2));
      };

  ExecAfterRestoreTS =
      [&conn, &conn_yugabyte](const std::string& prefix, const std::string& option) {
        const auto table_name = prefix + "_table";
        const auto table_name_3 = prefix + "_table_3";

        LOG(INFO) << Format("Create table 'demo.$0'", table_name_3);
        ASSERT_OK(conn.ExecuteFormat("CREATE TABLE $0 (key SERIAL, value TEXT) $1",
            table_name_3, option));
        ASSERT_OK(conn.ExecuteFormat("INSERT INTO $0 (value) values ('before')", table_name_3));

        LOG(INFO) << Format("Create table 'yugabyte.$0'", table_name_3);
        ASSERT_OK(conn_yugabyte.ExecuteFormat(
            "CREATE TABLE $0 (key SERIAL, value TEXT) $1", table_name_3, option));
        ASSERT_OK(conn_yugabyte.ExecuteFormat(
            "INSERT INTO $0 (value) values ('before')", table_name_3));

        LOG(INFO) << Format("Drop table 'demo.$0'", table_name);
        ASSERT_OK(conn.ExecuteFormat("DROP TABLE $0", table_name));
        LOG(INFO) << Format("Drop table 'yugabyte.$0'", table_name);
        ASSERT_OK(conn_yugabyte.ExecuteFormat("DROP TABLE $0", table_name));
      };

  CheckAfterPITR = [this, &conn_yugabyte](const std::string& prefix, const std::string& option) {
    auto conn = ASSERT_RESULT(ConnectToRestoredDb());
    const auto table_name = prefix + "_table";
    const auto table_name_2 = prefix + "_table_2";
    const auto table_name_3 = prefix + "_table_3";
    const auto new_table_name = prefix + "_table_new";

    // demo.table_name should be recreated.
    LOG(INFO) << Format("Select from demo.$0", table_name);
    auto res = ASSERT_RESULT(conn.FetchRow<std::string>(Format(
        "SELECT value FROM $0 where key=1", table_name)));
    ASSERT_EQ(res, "before");
    ASSERT_OK(conn.ExecuteFormat("INSERT INTO $0 (value) values ('after')", table_name));

    // demo.table_name_2 should remain as it was.
    LOG(INFO) << Format("Select from demo.$0", table_name_2);
    res = ASSERT_RESULT(conn.FetchRow<std::string>(Format(
        "SELECT value FROM $0 where key=1", table_name_2)));
    ASSERT_EQ(res, "before");
    ASSERT_OK(conn.ExecuteFormat("INSERT INTO $0 (value) values ('after')", table_name_2));

    // demo.table_name_3 should be dropped.
    LOG(INFO) << Format("Select from demo.$0", table_name_3);
    ASSERT_NOK(conn.FetchRow<std::string>(Format(
        "SELECT value FROM $0 where key=1", table_name_3)));

    // yugabyte.table_name shouldn't be recreated.
    LOG(INFO) << Format("Select from yugabyte.$0", table_name);
    ASSERT_NOK(conn_yugabyte.FetchRow<std::string>(Format(
        "SELECT value FROM $0 where key=1", table_name)));

    // yugabyte.table_name_2 should remain as it was.
    LOG(INFO) << Format("Select from yugabyte.$0", table_name_2);
    res = ASSERT_RESULT(conn_yugabyte.FetchRow<std::string>(Format(
        "SELECT value FROM $0 where key=1", table_name_2)));
    ASSERT_EQ(res, "before");
    ASSERT_OK(conn_yugabyte.ExecuteFormat(
        "INSERT INTO $0 (value) values ('after')", table_name_2));

    // yugabyte.table_name_3 should remain as it was.
    LOG(INFO) << Format("Select from yugabyte.$0", table_name_3);
    res = ASSERT_RESULT(conn_yugabyte.FetchRow<std::string>(Format(
        "SELECT value FROM $0 where key=1", table_name_3)));
    ASSERT_EQ(res, "before");
    ASSERT_OK(conn_yugabyte.ExecuteFormat(
        "INSERT INTO $0 (value) values ('after')", table_name_3));

    // Verify that we are able to create more sequences post restore.
    LOG(INFO) << "Create table " << new_table_name;
    ASSERT_OK(conn.ExecuteFormat("CREATE TABLE $0 (key SERIAL, value TEXT) $1",
        new_table_name, option));
    ASSERT_OK(conn.ExecuteFormat("INSERT INTO $0 (value) values ('before')", new_table_name));
  };

  RunTestWithColocatedParam(schedule_id);
}

TEST_P(
    YbAdminSnapshotScheduleTestWithYsqlColocationRestoreParam,
    PgsqlSequencePartialCleanupAfterRestore) {
  auto schedule_id = ASSERT_RESULT(PreparePgWithColocatedParam());
  auto conn = ASSERT_RESULT(PgConnect(client::kTableName.namespace_name()));
  // Connection to yugabyte database.
  auto conn_yugabyte = ASSERT_RESULT(PgConnect());

  std::string table_name = "test_table";
  std::string sequence_name = "test_value_seq";

  LOG(INFO) << Format("Create table 'demo.$0'", table_name);
  ASSERT_OK(conn.ExecuteFormat("CREATE TABLE $0 (key INT PRIMARY KEY, value INT)", table_name));
  LOG(INFO) << Format("Create table 'yugabyte.$0'", table_name);
  ASSERT_OK(conn_yugabyte.ExecuteFormat(
      "CREATE TABLE $0 (key INT PRIMARY KEY, value INT)", table_name));

  Timestamp time = ASSERT_RESULT(GetCurrentTime());
  LOG(INFO) << "Time noted to restore the database back: " << time;

  LOG(INFO) << Format("Create sequence 'demo.$0'", sequence_name);
  ASSERT_OK(conn.ExecuteFormat("CREATE SEQUENCE $0 INCREMENT 5", sequence_name));
  LOG(INFO) << Format("Create sequence 'yugabyte.$0'", sequence_name);
  ASSERT_OK(conn_yugabyte.ExecuteFormat("CREATE SEQUENCE $0 INCREMENT 5", sequence_name));

  ASSERT_OK(conn.ExecuteFormat(
      "INSERT INTO $0 VALUES (1, nextval('$1'))", table_name, sequence_name));
  ASSERT_OK(conn_yugabyte.ExecuteFormat(
      "INSERT INTO $0 VALUES (1, nextval('$1'))", table_name, sequence_name));

  // Restore client::kTableName.namespace_name to the time that it doesn't have any sequence. Its
  // sequence data will be cleaned up, while sequences from other namespaces should not be affected.
  LOG(INFO) << "Perform a Restore to the time noted above";
  ASSERT_OK(RestoreSnapshotSchedule(schedule_id, time));

  conn = ASSERT_RESULT(ConnectToRestoredDb());
  std::string insert_query =
      "INSERT INTO " + table_name + " VALUES ($0, nextval('" + sequence_name + "'))";
  LOG(INFO) << "Insert query " << insert_query;
  ASSERT_OK(WaitForInsertQueryToStopWorking(insert_query, &conn, 2));

  ASSERT_OK(conn_yugabyte.ExecuteFormat(
      "INSERT INTO $0 VALUES (2, nextval('$1'))", table_name, sequence_name));
  auto res = ASSERT_RESULT(conn_yugabyte.FetchRow<int32_t>(Format(
      "SELECT value FROM $0 where key=2", table_name)));
  // Here value should be 6 because the sequence isn't restored and the previous insert has value 1.
  ASSERT_EQ(res, 6);

  ASSERT_OK(conn.ExecuteFormat("CREATE SEQUENCE $0 INCREMENT 5", sequence_name));
  ASSERT_OK(conn.ExecuteFormat(
      "INSERT INTO $0 VALUES (1, nextval('$1'))", table_name, sequence_name));
}

class YbAdminSnapshotScheduleTestWithYsqlAndNoPackedRow
    : public YbAdminSnapshotScheduleTestWithYsql {
 public:
  void UpdateMiniClusterOptions(ExternalMiniClusterOptions* opts) override {
    YbAdminSnapshotScheduleTestWithYsql::UpdateMiniClusterOptions(opts);
    opts->extra_tserver_flags.emplace_back("--ysql_enable_packed_row=false");
    opts->extra_master_flags.emplace_back("--ysql_enable_packed_row=false");
  }
};

TEST_F_EX(YbAdminSnapshotScheduleTest, PgsqlTestMonotonicSequenceNoPacked,
          YbAdminSnapshotScheduleTestWithYsqlAndNoPackedRow) {
  auto schedule_id = ASSERT_RESULT(PreparePg());
  auto conn = ASSERT_RESULT(PgConnect(client::kTableName.namespace_name()));
  ASSERT_OK(conn.Execute("CREATE SEQUENCE seq_1 INCREMENT 2"));
  // last_value column in sequences_data table should be 1 currently.
  // Record this timestamp for restoration.
  Timestamp time = ASSERT_RESULT(GetCurrentTime());

  // Once I read in the first value, last_values should change to 199
  // (since caches are of size 100). Read 50 values.
  for (int i = 1; i <= 99; i += 2) {
    auto result = ASSERT_RESULT(conn.FetchRow<int64_t>("SELECT nextval('seq_1')"));
    LOG(INFO) << "Iteration: " << i << ", seq value: " << result;
    ASSERT_EQ(result, i);
  }

  // Restore to time noted above.
  ASSERT_OK(RestoreSnapshotSchedule(schedule_id, time));

  // The entire data should be wiped out now. Cache should still be at 99.
  // last_value column should not be reverted to 1 but instead remain 199.
  // The first 50 values should be 101,103...,199 due to the cache.
  // Subsequent values should not start from 1 but instead be 201,203...
  // since last_value was not reverted.
  for (int i = 101; i <= 399; i += 2) {
    auto result = ASSERT_RESULT(conn.FetchRow<int64_t>("SELECT nextval('seq_1')"));
    LOG(INFO) << "Iteration: " << i << ", seq value: " << result;
    ASSERT_EQ(result, i);
  }
}

class YbAdminSnapshotScheduleTestPerDbCatalogVersion : public YbAdminSnapshotScheduleTestWithYsql {
 public:
  Status PrepareDbCatalogVersion(pgwrapper::PGConn* conn) {
    LOG(INFO) << "Preparing pg_yb_catalog_version to have one row per database";
    RETURN_NOT_OK(conn->Execute("SET yb_non_ddl_txn_for_sys_tables_allowed=1"));
    // "ON CONFLICT DO NOTHING" is only needed for the case where the cluster already has
    // these rows.
    RETURN_NOT_OK(conn->Execute("INSERT INTO pg_catalog.pg_yb_catalog_version "
                                "SELECT oid, 1, 1 from pg_catalog.pg_database where oid != 1 "
                                "ON CONFLICT DO NOTHING"));
    return Status::OK();
  }

  using Version = uint64_t;

  struct CatalogVersion {
    Version current_version;
    Version last_breaking_version;
  };

  using MasterCatalogVersionMap = std::unordered_map<Oid, CatalogVersion>;

  static Result<MasterCatalogVersionMap> GetMasterCatalogVersionMap(pgwrapper::PGConn* conn) {
    const auto rows = VERIFY_RESULT((
        conn->FetchRows<pgwrapper::PGOid, pgwrapper::PGUint64, pgwrapper::PGUint64>(
          "SELECT * FROM pg_yb_catalog_version")));
    SCHECK(!rows.empty(), IllegalState, "empty version map");
    MasterCatalogVersionMap result;
    std::string output;
    for (const auto& [db_oid, current_version, last_breaking_version] : rows) {
      result.emplace(db_oid, CatalogVersion{current_version, last_breaking_version});
      if (!output.empty()) {
        output += ", ";
      }
      output += Format("($0, $1, $2)", db_oid, current_version, last_breaking_version);
    }
    LOG(INFO) << "Catalog version map: " << output;
    return result;
  }
};

TEST_F_EX(YbAdminSnapshotScheduleTest, PgsqlTestPerDbCatalogVersion,
          YbAdminSnapshotScheduleTestPerDbCatalogVersion) {
  auto schedule_id = ASSERT_RESULT(PreparePg());

  // Per-database catalog version mode is now mandatory.
  auto conn_yb = ASSERT_RESULT(PgConnect("yugabyte"));
  ASSERT_OK(PrepareDbCatalogVersion(&conn_yb));

  // Create another db.
  conn_yb = ASSERT_RESULT(PgConnect("yugabyte"));
  ASSERT_OK(conn_yb.Execute("CREATE DATABASE demo2"));

  // Create a table on this database and issue a few alters to bump up the catalog version.
  auto conn = ASSERT_RESULT(PgConnect(client::kTableName.namespace_name()));
  LOG(INFO) << "Create table 'test_table'";
  ASSERT_OK(conn.Execute("CREATE TABLE test_table (key INT PRIMARY KEY, value INT)"));

  // Note down the time to restore, we'll be restoring to this time.
  auto time = ASSERT_RESULT(GetCurrentTime());

  // Issue a few alters to bump up the catalog version.
  ASSERT_OK(conn.Execute("ALTER TABLE test_table ADD COLUMN value2 INT"));
  ASSERT_OK(conn.Execute("ALTER TABLE test_table ADD COLUMN value3 INT"));

  // Wait for catalog version to be propagated.
  SleepFor(MonoDelta::FromSeconds(2 * kTimeMultiplier));

  // Create demo3.
  ASSERT_OK(conn_yb.Execute("CREATE DATABASE demo3"));

  auto ns_list = ASSERT_RESULT(client_->ListNamespaces());
  std::string my_ns_id;
  std::string demo2_ns_id;
  std::string demo3_ns_id;

  for (const auto& ns : ns_list) {
    if (ns.id.name() == client::kTableName.namespace_name()) {
      my_ns_id = ns.id.id();
    } else if (ns.id.name() == "demo2") {
      demo2_ns_id = ns.id.id();
    } else if (ns.id.name() == "demo3") {
      demo3_ns_id = ns.id.id();
    }
  }
  ASSERT_FALSE(my_ns_id.empty());
  ASSERT_FALSE(demo2_ns_id.empty());
  ASSERT_FALSE(demo3_ns_id.empty());

  auto my_ns_oid = ASSERT_RESULT(GetPgsqlDatabaseOid(my_ns_id));
  auto demo2_ns_oid = ASSERT_RESULT(GetPgsqlDatabaseOid(demo2_ns_id));
  auto demo3_ns_oid = ASSERT_RESULT(GetPgsqlDatabaseOid(demo3_ns_id));

  LOG(INFO) << "DB OID of my_keyspace " << my_ns_oid;
  LOG(INFO) << "DB OID of demo2 " << demo2_ns_oid;
  LOG(INFO) << "DB OID of demo3 " << demo3_ns_oid;

  // Drop demo2.
  ASSERT_OK(conn_yb.Execute("DROP DATABASE demo2"));

  // Note the catalog version of all the databases.
  auto map_before_restore = ASSERT_RESULT(GetMasterCatalogVersionMap(&conn));

  // Restore to time noted above.
  ASSERT_OK(RestoreSnapshotSchedule(schedule_id, time));

  // Wait for catalog version to be propagated.
  SleepFor(MonoDelta::FromSeconds(2 * kTimeMultiplier));

  // Get the map again
  auto map_after_restore = ASSERT_RESULT(GetMasterCatalogVersionMap(&conn));

  // only for this db the catalog version should change.
  bool found_demo3 = false;
  bool found_my_ns = false;
  for (const auto& [Oid, CatalogVersion] : map_after_restore) {
    // demo2 has been dropped.
    ASSERT_NE(Oid, demo2_ns_oid);
    if (Oid == demo3_ns_oid) {
      found_demo3 = true;
    }
    if (Oid == my_ns_oid) {
      found_my_ns = true;
    }
    ASSERT_TRUE(map_before_restore.contains(Oid));
    if (Oid != my_ns_oid) {
      ASSERT_EQ(CatalogVersion.current_version, map_before_restore[Oid].current_version);
      ASSERT_EQ(
          CatalogVersion.last_breaking_version, map_before_restore[Oid].last_breaking_version);
    } else {
      ASSERT_EQ(CatalogVersion.current_version, map_before_restore[Oid].current_version + 1);
      ASSERT_EQ(
          CatalogVersion.last_breaking_version, map_before_restore[Oid].last_breaking_version);
    }
    map_before_restore.erase(Oid);
  }
  ASSERT_TRUE(map_before_restore.empty());
  ASSERT_TRUE(found_demo3);
  ASSERT_TRUE(found_my_ns);
}

TEST_P(YbAdminSnapshotScheduleTestWithYsqlColocationParam, RestoreDroppedTablegroup) {
  auto schedule_id = ASSERT_RESULT(PreparePg(YsqlColocationConfig::kTablegroup));
  auto conn = ASSERT_RESULT(PgConnect(client::kTableName.namespace_name()));

  std::string create_table_sql = "CREATE TABLE $0 (key INT PRIMARY KEY, value TEXT) TABLEGROUP $1";

  LOG(INFO) << Format("Create table 'test_table' under '$0'", kTablegroupName);
  ASSERT_OK(conn.ExecuteFormat(create_table_sql, "test_table", kTablegroupName));
  LOG(INFO) << "Insert some rows to 'test_table'";
  ASSERT_OK(conn.Execute("INSERT INTO test_table VALUES (1, 'before')"));

  Timestamp time = ASSERT_RESULT(GetCurrentTime());
  LOG(INFO) << "Time noted to restore the database back: " << time;

  ASSERT_OK(conn.Execute("DROP TABLE test_table"));
  ASSERT_OK(conn.ExecuteFormat("DROP TABLEGROUP $0", kTablegroupName));
  ASSERT_NOK(conn.ExecuteFormat(create_table_sql, "test_table_2", kTablegroupName));

  // Check all the tablets are hidden.
  ASSERT_OK(WaitFor([this]() -> Result<bool> {
    bool all_tablets_hidden = true;
    for (size_t i = 0; i < cluster_->num_tablet_servers(); i++) {
      auto proxy = cluster_->GetTServerProxy<tserver::TabletServerServiceProxy>(i);
      tserver::ListTabletsRequestPB req;
      tserver::ListTabletsResponsePB resp;
      rpc::RpcController controller;
      controller.set_timeout(30s);
      RETURN_NOT_OK(proxy.ListTablets(req, &resp, &controller));
      for (const auto& tablet : resp.status_and_schema()) {
        if (tablet.tablet_status().namespace_name() == client::kTableName.namespace_name()) {
          LOG(INFO) << "Tablet " << tablet.tablet_status().tablet_id() << " of table "
                    << tablet.tablet_status().table_name() << ", hidden status "
                    << tablet.tablet_status().is_hidden();
          all_tablets_hidden = all_tablets_hidden && tablet.tablet_status().is_hidden();
        }
      }
    }
    return all_tablets_hidden;
  }, 30s, "Wait for all the tablets marking as hidden."));

  LOG(INFO) << "Perform a Restore to the time noted above";
  ASSERT_OK(RestoreSnapshotSchedule(schedule_id, time));

  LOG(INFO) << "Select data from 'test_table' after restore";
  std::string query = "SELECT value FROM test_table WHERE key = 1";
  ASSERT_OK(WaitForSelectQueryToMatchExpectation(query, "before", &conn));

  ASSERT_OK(conn.ExecuteFormat(create_table_sql, "test_table_2", kTablegroupName));
  ASSERT_OK(conn.Execute("INSERT INTO test_table_2 VALUES (1, 'after')"));
}

TEST_P(YbAdminSnapshotScheduleTestWithYsqlColocationParam, DropTablegroupWithRestoredTable) {
  // Verify when a tablegroup child table is HIDDEN in both current and restoring time, then PITR
  // should NOT unhide it accidently.
  auto schedule_id = ASSERT_RESULT(PreparePg(YsqlColocationConfig::kTablegroup));
  auto conn = ASSERT_RESULT(PgConnect(client::kTableName.namespace_name()));

  LOG(INFO) << Format("Create table 'test_table' under '$0'", kTablegroupName);
  ASSERT_OK(conn.ExecuteFormat(
      "CREATE TABLE test_table (key INT, value TEXT) TABLEGROUP $0", kTablegroupName));
  LOG(INFO) << "Insert some rows to 'test_table'";
  ASSERT_OK(conn.Execute("INSERT INTO test_table VALUES (1, 'before')"));

  LOG(INFO) << Format("Create table 'test_table_2' under '$0'", kTablegroupName);
  ASSERT_OK(conn.ExecuteFormat(
      "CREATE TABLE test_table_2 (key INT, value TEXT) TABLEGROUP $0", kTablegroupName));
  LOG(INFO) << "Drop table 'test_table_2'";
  ASSERT_OK(conn.Execute("DROP TABLE test_table_2"));

  Timestamp time = ASSERT_RESULT(GetCurrentTime());
  LOG(INFO) << "Time noted to restore the database back: " << time;

  ASSERT_OK(conn.Execute("DROP TABLE test_table"));

  LOG(INFO) << "Perform a Restore to the time noted above";
  ASSERT_OK(RestoreSnapshotSchedule(schedule_id, time));

  LOG(INFO) << "Insert data to 'test_table' after restore";
  std::string query = "INSERT INTO test_table VALUES (1, 'after')";
  ASSERT_OK(WaitForInsertQueryToSucceed(query, &conn));

  LOG(INFO) << Format("Drop the tablegroup '$0'", kTablegroupName);
  ASSERT_NOK(conn.ExecuteFormat("DROP TABLEGROUP $0", kTablegroupName));

  LOG(INFO) << "Drop table 'test_table'";
  ASSERT_OK(conn.Execute("DROP TABLE test_table"));
  ASSERT_OK(conn.ExecuteFormat("DROP TABLEGROUP $0", kTablegroupName));
}

TEST_P(YbAdminSnapshotScheduleTestWithYsqlColocationParam, RestoreWithTwoTablegroups) {
  // Verify PITR restore does HIDE the current tablegroup which didn't exist in the restoring time
  // and recover the one exists in the restoring time.
  auto schedule_id = ASSERT_RESULT(PreparePg(YsqlColocationConfig::kTablegroup));
  auto conn = ASSERT_RESULT(PgConnect(client::kTableName.namespace_name()));

  LOG(INFO) << Format("Create table 'test_table' under '$0'", kTablegroupName);
  ASSERT_OK(conn.ExecuteFormat(
      "CREATE TABLE test_table (key INT, value TEXT) TABLEGROUP $0", kTablegroupName));
  LOG(INFO) << "Insert some rows to 'test_table'";
  ASSERT_OK(conn.Execute("INSERT INTO test_table VALUES (1, 'before')"));

  Timestamp time = ASSERT_RESULT(GetCurrentTime());
  LOG(INFO) << "Time noted to restore the database back: " << time;

  ASSERT_OK(conn.Execute("DROP TABLE test_table"));
  ASSERT_OK(conn.ExecuteFormat("DROP TABLEGROUP $0", kTablegroupName));
  LOG(INFO) << "Create a new tablegroup 'test_tg'";
  ASSERT_OK(conn.Execute("CREATE TABLEGROUP test_tg"));

  LOG(INFO) << "Perform a Restore to the time noted above";
  ASSERT_OK(RestoreSnapshotSchedule(schedule_id, time));

  LOG(INFO) << "Insert data to 'test_table' after restore";
  std::string insert_sql = "INSERT INTO test_table VALUES (1, 'after')";
  ASSERT_OK(WaitForInsertQueryToSucceed(insert_sql, &conn));

  std::string query =
      "CREATE TABLE test_table_2 (key INT PRIMARY KEY, value TEXT) TABLEGROUP $0";
  LOG(INFO) << Format("Create table 'test_table' under '$0'", kTablegroupName);
  ASSERT_OK(conn.ExecuteFormat(query, kTablegroupName));

  LOG(INFO) << "Create table 'test_table_2' under 'test_tg'";
  ASSERT_NOK(conn.ExecuteFormat(query, "test_tg"));
}

TEST_P(YbAdminSnapshotScheduleTestWithYsqlColocationParam, TablegroupGCAfterRestore) {
  // Verify the tablegroup gets cleaned up if it is marked as HIDDEN after PITR restore and
  // goes out of retention period.
  auto schedule_id = ASSERT_RESULT(PreparePg(
      YsqlColocationConfig::kNotColocated, kInterval, kInterval * 2));
  auto conn = ASSERT_RESULT(PgConnect(client::kTableName.namespace_name()));

  Timestamp time = ASSERT_RESULT(GetCurrentTime());
  LOG(INFO) << "Time noted to restore the database back: " << time;

  LOG(INFO) << Format("Create tablegroup '$0'", kTablegroupName);
  ASSERT_OK(conn.ExecuteFormat("CREATE TABLEGROUP $0", kTablegroupName));

  std::string child_table_name = "test_table_gc";
  LOG(INFO) << Format("Create table '$0' under '$1'", child_table_name, kTablegroupName);
  ASSERT_OK(conn.ExecuteFormat(
      "CREATE TABLE $0 (key INT, value TEXT) TABLEGROUP $1", child_table_name, kTablegroupName));
  ASSERT_OK(conn.ExecuteFormat("INSERT INTO $0 VALUES (1, 'before')", child_table_name));

  auto tablegroups = ASSERT_RESULT(client_->ListTablegroups(client::kTableName.namespace_name()));
  ASSERT_EQ(tablegroups.size(), 1);
  TableId parent_table_id = GetTablegroupParentTableId(tablegroups[0].id());
  LOG(INFO) << "Tablegroup parent table name: " << parent_table_id;

  LOG(INFO) << "Perform a Restore to the time noted above";
  ASSERT_OK(RestoreSnapshotSchedule(schedule_id, time));

  // We give 2 rounds of retention period for cleanup.
  auto deadline = CoarseMonoClock::now() + kInterval * 4;
  ASSERT_OK(Wait([this, child_table_name, parent_table_id, deadline]() -> Result<bool> {
    bool tablegroup_deleted_cascade = true;
    auto proxy = cluster_->GetLeaderMasterProxy<master::MasterDdlProxy>();
    master::ListTablesRequestPB req;
    master::ListTablesResponsePB resp;
    rpc::RpcController controller;
    controller.set_deadline(deadline);
    req.mutable_namespace_()->set_name(client::kTableName.namespace_name());
    req.mutable_namespace_()->set_database_type(YQL_DATABASE_PGSQL);
    req.set_include_not_running(true);
    RETURN_NOT_OK(proxy.ListTables(req, &resp, &controller));
    for (const auto& table : resp.tables()) {
      if (table.name() == child_table_name || table.id() == parent_table_id) {
        tablegroup_deleted_cascade = tablegroup_deleted_cascade &&
            table.state() == master::SysTablesEntryPB::DELETED;
      }
    }
    return tablegroup_deleted_cascade;
  }, deadline, "Wait for tablegroup and its child table marking as DELETED."));

  // The tablets will be deleted once the tservers heartbeat and the master responds that the tablet
  // is deleted.
  ASSERT_OK(WaitFor([&]() -> Result<bool> {
    for (size_t i = 0; i < cluster_->num_tablet_servers(); i++) {
      auto proxy = cluster_->GetTServerProxy<tserver::TabletServerServiceProxy>(i);
      tserver::ListTabletsRequestPB req;
      tserver::ListTabletsResponsePB resp;
      rpc::RpcController controller;
      controller.set_timeout(30s);
      RETURN_NOT_OK(proxy.ListTablets(req, &resp, &controller));
      for (const auto& tablet : resp.status_and_schema()) {
        if (tablet.tablet_status().namespace_name() == client::kTableName.namespace_name()) {
          return false;
        }
      }
    }
    return true;
  }, 10s * kTimeMultiplier, "Wait for tablets to be deleted on tservers"));
}

class YbAdminSnapshotScheduleTestWithYsqlRetention : public YbAdminSnapshotScheduleTestWithYsql {
 public:
  void UpdateMiniClusterOptions(ExternalMiniClusterOptions* opts) override {
    YbAdminSnapshotScheduleTestWithYsql::UpdateMiniClusterOptions(opts);
    opts->extra_tserver_flags.emplace_back("--timestamp_history_retention_interval_sec=0");
    opts->extra_master_flags.emplace_back("--timestamp_history_retention_interval_sec=0");
    opts->extra_tserver_flags.emplace_back(
        "--timestamp_syscatalog_history_retention_interval_sec=0");
    opts->extra_master_flags.emplace_back(
        "--timestamp_syscatalog_history_retention_interval_sec=0");
    opts->extra_master_flags.emplace_back("--enable_db_clone=true");
  }
};

TEST_F_EX(YbAdminSnapshotScheduleTest, SysCatalogRetention,
          YbAdminSnapshotScheduleTestWithYsqlRetention) {
  auto schedule_id = ASSERT_RESULT(PreparePg(YsqlColocationConfig::kNotColocated, 300s, 1200s));
  auto conn = ASSERT_RESULT(PgConnect(client::kTableName.namespace_name()));
  for (int i = 1; i <= 50; i++) {
    ASSERT_OK(conn.ExecuteFormat("CREATE TABLE t$0(id INT PRIMARY KEY, name TEXT)", i));
  }
  // Note down the time.
  auto time = ASSERT_RESULT(GetCurrentTime());
  for (int i = 1; i <= 50; i++) {
    ASSERT_OK(conn.ExecuteFormat("DROP TABLE t$0", i));
  }
  // Flush and compact sys catalog. The original create table entries should not be
  // removed.
  ASSERT_OK(FlushAndCompactSysCatalog(cluster_.get(), 300s));
  // Restore to time noted above.
  ASSERT_OK(RestoreSnapshotSchedule(schedule_id, time));

  // Tables should exist now.
  for (int i = 1; i <= 50; i++) {
    ASSERT_OK(conn.ExecuteFormat("INSERT INTO t$0 (id, name) VALUES (1, 'after')", i));
  }
}

TEST_F_EX(YbAdminSnapshotScheduleTest, SysCatalogRetentionWithFastPitr,
          YbAdminSnapshotScheduleTestWithYsqlRetention) {
  auto schedule_id = ASSERT_RESULT(PreparePg(YsqlColocationConfig::kNotColocated, 30s, 600s));
  auto conn = ASSERT_RESULT(PgConnect(client::kTableName.namespace_name()));
  // Create 10 tables.
  for (int i = 1; i <= 10; i++) {
    ASSERT_OK(conn.ExecuteFormat("CREATE TABLE t$0(id INT PRIMARY KEY, name TEXT)", i));
  }
  // Enable fast pitr.
  ASSERT_OK(cluster_->SetFlagOnMasters("enable_fast_pitr", "true"));
  // Note down the time.
  auto time = ASSERT_RESULT(GetCurrentTime());

  for (int i = 1; i <= 10; i++) {
    ASSERT_OK(conn.ExecuteFormat("DROP TABLE t$0", i));
  }

  // Wait for at least one more snapshot.
  ASSERT_OK(WaitForMoreSnapshots(schedule_id, 300s, 2, "Wait for 2 more snapshots"));

  // Flush and compact sys catalog. The original create table entries should not be
  // removed.
  ASSERT_OK(FlushAndCompactSysCatalog(cluster_.get(), 300s));
  // Restore to time noted above.
  ASSERT_OK(RestoreSnapshotSchedule(schedule_id, time));

  // Tables should exist now.
  for (int i = 1; i <= 10; i++) {
    ASSERT_OK(conn.ExecuteFormat("INSERT INTO t$0 (id, name) VALUES (1, 'after')", i));
  }
}

// Clone to a time earlier than the creation time of the last 2 snapshots of the schedule.
// The default retention is disabled to make sure the schedule retention is the only factor
// controlling the retention policy.
TEST_F_EX(
    YbAdminSnapshotScheduleTest, SysCatalogRetentionWithClone,
    YbAdminSnapshotScheduleTestWithYsqlRetention) {
  auto schedule_id = ASSERT_RESULT(PreparePg(YsqlColocationConfig::kNotColocated, 30s, 600s));
  auto conn = ASSERT_RESULT(PgConnect(client::kTableName.namespace_name()));
  // Create 10 tables.
  for (int i = 1; i <= 10; i++) {
    ASSERT_OK(conn.ExecuteFormat("CREATE TABLE t$0(id INT PRIMARY KEY, name TEXT)", i));
  }
  // Note down the time.
  auto time = ASSERT_RESULT(GetCurrentTime());

  for (int i = 1; i <= 10; i++) {
    ASSERT_OK(conn.ExecuteFormat("DROP TABLE t$0", i));
  }

  // Wait for at least one more snapshot.
  ASSERT_OK(WaitForMoreSnapshots(schedule_id, 300s, 2, "Wait for 2 more snapshots"));

  // Flush and compact sys catalog. The original create table entries should not be
  // removed.
  ASSERT_OK(FlushAndCompactSysCatalog(cluster_.get(), 300s));
  // Clone to time noted above.
  auto target_db_name = "target_db";
  ASSERT_OK(conn.ExecuteFormat(
      "CREATE DATABASE $0 TEMPLATE $1 AS OF $2", target_db_name,
      client::kTableName.namespace_name(), time.ToInt64()));
  auto target_conn = ASSERT_RESULT(PgConnect(target_db_name));
  // Tables should exist now.
  for (int i = 1; i <= 10; i++) {
    ASSERT_OK(target_conn.ExecuteFormat("INSERT INTO t$0 (id, name) VALUES (1, 'after')", i));
  }
}

template<const char* initial_sys_catalog_snapshot_name>
class YbAdminSnapshotScheduleUpgradeTestWithYsqlBase : public YbAdminSnapshotScheduleTestWithYsql {
  std::vector<std::string> ExtraMasterFlags() override {
    // To speed up tests.
    std::string build_type;
#if defined ADDRESS_SANITIZER || defined THREAD_SANITIZER
    // In the version of YugabyteDB where the old sys catalog snapshot was generated, the debug
    // build had a column representation now used only in ASAN and TSAN builds. See
    // src/yb/common/column_id.h file history for details.
    build_type = "sanitizers";
#elif defined __APPLE__
    // Mac builds have a different snapshot due to different system collations.
    build_type = "mac";
#else
    // Debug and release Linux builds use the "release" snapshot.
    build_type = "release";
#endif
    std::string initial_sys_catalog_snapshot_full_path =
        sys_catalog_snapshot_path + initial_sys_catalog_snapshot_name + "_" + build_type;
    return { "--snapshot_coordinator_cleanup_delay_ms=1000",
             "--snapshot_coordinator_poll_interval_ms=500",
             "--enable_automatic_tablet_splitting=true",
             "--enable_transactional_ddl_gc=false",
             "--initial_sys_catalog_snapshot_path=" + initial_sys_catalog_snapshot_full_path };
  }
};

using YbAdminSnapshotScheduleUpgradeTestWithYsql =
    YbAdminSnapshotScheduleUpgradeTestWithYsqlBase<oldest_sys_catalog_snapshot_name>;

using YbAdminSnapshotScheduleUpgradeTestWithYsqlPg11 =
    YbAdminSnapshotScheduleUpgradeTestWithYsqlBase<pg11_old_sys_catalog_snapshot_name>;

TEST_F(YbAdminSnapshotScheduleUpgradeTestWithYsql,
       PgsqlTestOldSysCatalogSnapshot) {
  ASSERT_OK(PrepareCommon());
  // The old snapshot has no yb_system; let the bootstrap's CREATE DATABASE finish first.
  ASSERT_OK(pgwrapper::WaitForListenNotifyBootstrap(
      [this] { return PgConnect(master::kYbSystemDbName); }));
  auto schedule_id = ASSERT_RESULT(PreparePg());
  auto conn = ASSERT_RESULT(PgConnect(client::kTableName.namespace_name()));

  ASSERT_OK(conn.Execute("CREATE TABLE test_table (key INT PRIMARY KEY, value TEXT)"));
  ASSERT_OK(conn.Execute("INSERT INTO test_table VALUES (1, 'before')"));

  Timestamp time = ASSERT_RESULT(GetCurrentTime());
  ASSERT_OK(conn.Execute("DROP TABLE test_table"));

  ASSERT_OK(RestoreSnapshotSchedule(schedule_id, time));

  auto res = ASSERT_RESULT(conn.FetchRow<std::string>(
      "SELECT value FROM test_table WHERE key = 1"));
  ASSERT_EQ(res, "before");
  ASSERT_OK(conn.Execute("UPDATE test_table SET value = 'after'"));
  res = ASSERT_RESULT(conn.FetchRow<std::string>("SELECT value FROM test_table WHERE key = 1"));
  ASSERT_EQ(res, "after");
}

TEST_F(
    YbAdminSnapshotScheduleUpgradeTestWithYsqlPg11,
    YB_DISABLE_TEST(PgsqlTestMigrationFromEarliestSysCatalogSnapshot)) {
  auto schedule_id = ASSERT_RESULT(PreparePg());
  auto conn = ASSERT_RESULT(PgConnect(client::kTableName.namespace_name()));
  LOG(INFO) << "Assert pg_yb_migration table does not exist.";
  std::string query = "SELECT count(*) FROM pg_yb_migration LIMIT 1";
  auto query_status = conn.Execute(query);
  ASSERT_NOK(query_status);
  ASSERT_STR_CONTAINS(query_status.message().ToBuffer(), "does not exist");
  LOG(INFO) << "Save time to restore to.";
  Timestamp time = ASSERT_RESULT(GetCurrentTime());
  LOG(INFO) << "Run upgrade_ysql to create and populate pg_yb_migration table.";
  auto result = ASSERT_RESULT(CallAdmin("--timeout_ms", 19 * 60 * 1000, "upgrade_ysql"));
  LOG(INFO) << "Assert pg_yb_migration table exists.";
  ASSERT_RESULT(conn.FetchRow<int64_t>(query));
  auto restore_status = RestoreSnapshotSchedule(schedule_id, time);
  LOG(INFO) << "Assert restore fails because of system catalog changes.";
  ASSERT_NOK(restore_status);
  ASSERT_STR_CONTAINS(
      restore_status.message().ToBuffer(),
      "Snapshot state and current state have different system catalogs");
}

TEST_F(YbAdminSnapshotScheduleTest, UndeleteIndex) {
  auto schedule_id = ASSERT_RESULT(PrepareCql());

  auto conn = ASSERT_RESULT(CqlConnect(client::kTableName.namespace_name()));

  ASSERT_OK(conn.ExecuteQuery(
      "CREATE TABLE test_table (key INT PRIMARY KEY, value TEXT) "
      "WITH transactions = { 'enabled' : true }"));
  ASSERT_OK(conn.ExecuteQuery("CREATE UNIQUE INDEX test_table_idx ON test_table (value)"));

  // Wait for backfill to complete.
  // TODO(Sanket): We should remove this sleep once
  // https://github.com/yugabyte/yugabyte-db/issues/13744 is fixed.
  SleepFor(MonoDelta::FromSeconds(5 * kTimeMultiplier));

  ASSERT_OK(conn.ExecuteQuery("INSERT INTO test_table (key, value) VALUES (1, 'value')"));

  Timestamp time(ASSERT_RESULT(WallClock()->Now()).time_point);

  ASSERT_OK(conn.ExecuteQuery("DROP INDEX test_table_idx"));

  ASSERT_OK(conn.ExecuteQuery("INSERT INTO test_table (key, value) VALUES (3, 'value')"));

  ASSERT_OK(RestoreSnapshotSchedule(schedule_id, time));
  conn = ASSERT_RESULT(CqlConnect(client::kTableName.namespace_name()));

  ASSERT_NOK(conn.ExecuteQuery("INSERT INTO test_table (key, value) VALUES (5, 'value')"));

  auto res = ASSERT_RESULT(conn.FetchValue<int32_t>(
      "SELECT key FROM test_table WHERE value = 'value'"));

  ASSERT_EQ(res, 1);
}

TEST_F(YbAdminSnapshotScheduleTest, UndeleteIndexToBackfillTime) {
  auto schedule_id = ASSERT_RESULT(PrepareCql());

  auto conn = ASSERT_RESULT(CqlConnect(client::kTableName.namespace_name()));

  ASSERT_OK(conn.ExecuteQuery(
      "CREATE TABLE test_table (key INT PRIMARY KEY, value TEXT) "
      "WITH transactions = { 'enabled' : true }"));

  // Insert enough data so as to have a non-trivial backfill.
  for (int i = 0; i < 1000; i++) {
    ASSERT_OK(conn.ExecuteQuery(
        Format("INSERT INTO test_table (key, value) VALUES ($0, 'before$1')", i, i)));
  }

  // Leave the index in an inconsistent state.
  ASSERT_OK(cluster_->SetFlagOnMasters("TEST_skip_index_backfill", "true"));
  ASSERT_OK(conn.ExecuteQuery("CREATE UNIQUE INDEX test_table_idx ON test_table (value)"));

  auto time = ASSERT_RESULT(GetCurrentTime());
  LOG(INFO) << "Time to restore " << time.ToHumanReadableTime();

  ASSERT_OK(conn.ExecuteQuery("DROP INDEX test_table_idx"));

  ASSERT_OK(conn.ExecuteQuery("INSERT INTO test_table (key, value) VALUES (1001, 'after')"));

  ASSERT_OK(cluster_->SetFlagOnMasters("TEST_skip_index_backfill", "false"));

  LOG(INFO) << "Restoring to a time when backfill was in progress";
  ASSERT_OK(RestoreSnapshotSchedule(schedule_id, time));

  // Wait for backfill to complete.
  SleepFor(MonoDelta::FromSeconds(5 * kTimeMultiplier));

  // Check for unique constraint.
  for (int i = 0; i < 1000; i++) {
    auto err_msg = conn.ExecuteQuery(
        Format("INSERT INTO test_table (key, value) VALUES ($0, 'before$1')", i + 2000, i));
    ASSERT_FALSE(err_msg.ok());
    ASSERT_STR_CONTAINS(err_msg.ToString(), "Duplicate value disallowed by unique index");
  }

  auto res = ASSERT_RESULT(conn.FetchValue<int32_t>(
      "SELECT key FROM test_table WHERE value = 'before1'"));

  ASSERT_EQ(res, 1);
}

TEST_F(YbAdminSnapshotScheduleTest, RestoreDuringBackfill) {
  // While a backfill of a YCQL table in one keyspace is in progress, do a PITR on a separate YCQL
  // keyspace. This test checks the backfill completes successfully, regardless of the PITR.
  auto schedule_id = ASSERT_RESULT(PrepareCql());
  constexpr int pitr_row_cnt = 100;
  constexpr int backfill_row_cnt = 250;
  std::string pitr_table_name = "test_table";
  const auto backfill_yb_table =
      client::YBTableName(YQL_DATABASE_CQL, "backfill_kspace", "test_host_table");
  auto get_pitr_table_row_cnt = [&pitr_table_name](CassandraSession* conn) -> Result<int> {
    auto count = VERIFY_RESULT(
        conn->ExecuteAndRenderToString(Format("SELECT COUNT(*) from $0", pitr_table_name)));
    return std::stoi(count);
  };
  auto initialize_table = [](CassandraSession* conn, const std::string& table_name,
                             int row_cnt) -> Status {
    RETURN_NOT_OK(conn->ExecuteQuery(Format(
        "CREATE TABLE $0 (key INT PRIMARY KEY, value TEXT) WITH transactions = { 'enabled' : true "
        "}",
        table_name)));
    auto prepared = VERIFY_RESULT(
        conn->Prepare(Format("INSERT INTO $0 (key, value) VALUES (?, ?)", table_name)));
    auto batch = CassandraBatch(CassBatchType::CASS_BATCH_TYPE_LOGGED);
    int cnt = 1;
    for (int i = 0; i < row_cnt; ++i, ++cnt) {
      auto stmt = prepared.Bind();
      stmt.Bind(0, i);
      stmt.Bind(1, Format("$0", i));
      batch.Add(&stmt);
    }
    return conn->ExecuteBatch(batch);
  };
  auto conn = ASSERT_RESULT(CqlConnect(client::kTableName.namespace_name()));
  ASSERT_OK(initialize_table(&conn, pitr_table_name, pitr_row_cnt));
  ASSERT_EQ(ASSERT_RESULT(get_pitr_table_row_cnt(&conn)), pitr_row_cnt);
  ASSERT_OK(conn.ExecuteQuery(
      Format("CREATE KEYSPACE IF NOT EXISTS $0", backfill_yb_table.namespace_name())));

  auto backfill_conn = ASSERT_RESULT(CqlConnect(backfill_yb_table.namespace_name()));
  ASSERT_OK(initialize_table(&backfill_conn, backfill_yb_table.table_name(), backfill_row_cnt));

  auto time = ASSERT_RESULT(GetCurrentTime());
  ASSERT_OK(conn.ExecuteQuery(Format(
      "INSERT INTO $0 (key, value) VALUES ($1, '$2')", pitr_table_name, pitr_row_cnt + 1,
      pitr_row_cnt + 1)));
  ASSERT_OK(cluster_->SetFlagOnMasters("TEST_block_do_backfill", "true"));
  ASSERT_EQ(ASSERT_RESULT(get_pitr_table_row_cnt(&conn)), pitr_row_cnt + 1);
  ASSERT_OK(
      backfill_conn.ExecuteQuery("CREATE UNIQUE INDEX test_table_idx ON test_host_table (value)"));
  ASSERT_OK(RestoreSnapshotSchedule(schedule_id, time));
  ASSERT_OK(cluster_->SetFlagOnMasters("TEST_block_do_backfill", "false"));
  ASSERT_EQ(ASSERT_RESULT(get_pitr_table_row_cnt(&conn)), pitr_row_cnt);
  auto proxy = cluster_->GetLeaderMasterProxy<master::MasterDdlProxy>();

  LOG(INFO) << "Wait for index backfill to complete.";
  ASSERT_OK(WaitFor(
      [&proxy, &backfill_yb_table]() -> Result<bool> {
        master::GetTableSchemaRequestPB req;
        master::GetTableSchemaResponsePB resp;
        rpc::RpcController controller;
        backfill_yb_table.SetIntoTableIdentifierPB(req.mutable_table());
        RETURN_NOT_OK(proxy.GetTableSchema(req, &resp, &controller));
        if (resp.indexes_size() != 1) {
          return STATUS_FORMAT(
              IllegalState, "Expected to see 1 index for table, got: $0", resp.indexes_size());
        }
        return resp.indexes(0).index_permissions() ==
               IndexPermissions::INDEX_PERM_READ_WRITE_AND_DELETE;
      },
      200s * kTimeMultiplier, "Timed out waiting for index backfill to complete."));
}

// This test is for schema version patching after restore.
// Consider the following scenario, w/o patching:
//
// 1) Create table.
// 2) Add text column to table. Schema version - 1.
// 3) Insert values into table. Each CQL proxy suppose schema version 1 for this table.
// 4) Restore to time between (1) and (2). Schema version - 0.
// 5) Add int column to table. Schema version - 1.
// 6) Try insert values with wrong type into table.
//
// So table has schema version 1, but new column is INT.
// CQL proxy suppose schema version is also 1, but the last column is TEXT.
TEST_F(YbAdminSnapshotScheduleTest, AlterTable) {
  const auto kKeys = Range(10);

  auto schedule_id = ASSERT_RESULT(PrepareCql());

  auto conn = ASSERT_RESULT(CqlConnect(client::kTableName.namespace_name()));

  ASSERT_OK(conn.ExecuteQuery(
      "CREATE TABLE test_table (key INT PRIMARY KEY, value TEXT)"));

  for (auto key : kKeys) {
    ASSERT_OK(conn.ExecuteQuery(Format(
        "INSERT INTO test_table (key, value) VALUES ($0, 'A')", key)));
  }

  Timestamp time(ASSERT_RESULT(WallClock()->Now()).time_point);

  ASSERT_OK(conn.ExecuteQuery(
      "ALTER TABLE test_table ADD value2 TEXT"));

  for (auto key : kKeys) {
    ASSERT_OK(conn.ExecuteQuery(Format(
        "INSERT INTO test_table (key, value, value2) VALUES ($0, 'B', 'X')", key)));
  }

  ASSERT_OK(RestoreSnapshotSchedule(schedule_id, time));

  ASSERT_OK(conn.ExecuteQuery(
      "ALTER TABLE test_table ADD value2 INT"));

  for (auto key : kKeys) {
    // It would succeed on some TServers if we would not refresh metadata after restore.
    // But it should not succeed because of last column type.
    ASSERT_NOK(conn.ExecuteQuery(Format(
        "INSERT INTO test_table (key, value, value2) VALUES ($0, 'D', 'Y')", key)));
  }
}

TEST_F(YbAdminSnapshotScheduleTest, TestVerifyRestorationLogic) {
  const auto kKeys = Range(10);

  auto schedule_id = ASSERT_RESULT(PrepareCql());

  auto conn = ASSERT_RESULT(CqlConnect(client::kTableName.namespace_name()));

  ASSERT_OK(conn.ExecuteQuery(
      "CREATE TABLE test_table (key INT PRIMARY KEY, value TEXT)"));

  for (auto key : kKeys) {
    ASSERT_OK(conn.ExecuteQuery(Format(
        "INSERT INTO test_table (key, value) VALUES ($0, 'A')", key)));
  }

  ASSERT_OK(conn.ExecuteQuery("DROP TABLE test_table"));

  Timestamp time(ASSERT_RESULT(WallClock()->Now()).time_point);

  ASSERT_OK(conn.ExecuteQuery(
      "CREATE TABLE test_table1 (key INT PRIMARY KEY)"));

  for (auto key : kKeys) {
    ASSERT_OK(conn.ExecuteQuery(Format(
        "INSERT INTO test_table1 (key) VALUES ($0)", key)));
  }

  ASSERT_OK(RestoreSnapshotSchedule(schedule_id, time));

  // Reconnect because of caching issues with YCQL.
  conn = ASSERT_RESULT(CqlConnect(client::kTableName.namespace_name()));

  ASSERT_NOK(conn.ExecuteQuery("SELECT * from test_table"));

  ASSERT_OK(WaitFor([&conn]() -> Result<bool> {
    auto res = conn.ExecuteQuery("SELECT * from test_table1");
    if (res.ok()) {
      return false;
    }
    return true;
  }, 30s * kTimeMultiplier, "Wait for table to be deleted"));
}

TEST_F(YbAdminSnapshotScheduleTest, TestGCHiddenTables) {
  TestGCHiddenTables();
}

class YbAdminSnapshotScheduleTestWithYcqlPackedRow : public YbAdminSnapshotScheduleTestWithYsql {
 public:
  void UpdateMiniClusterOptions(ExternalMiniClusterOptions* opts) override {
    YbAdminSnapshotScheduleTestWithYsql::UpdateMiniClusterOptions(opts);
    opts->extra_tserver_flags.emplace_back("--ycql_enable_packed_row=true");
    opts->extra_master_flags.emplace_back("--ycql_enable_packed_row=true");
  }
};

TEST_F(YbAdminSnapshotScheduleTestWithYcqlPackedRow, GCHiddenTables) {
  TestGCHiddenTables();
}

void YbAdminSnapshotScheduleTest::TestGCHiddenTables() {
  const auto interval = 15s;
  const auto retention = 60s * kTimeMultiplier;
  auto schedule_id = ASSERT_RESULT(PrepareQl(interval, retention));

  auto session = client_->NewSession(60s);
  LOG(INFO) << "Create table";
  ASSERT_NO_FATALS(client::kv_table_test::CreateTable(
      client::Transactional::kTrue, 3, client_.get(), &table_));

  LOG(INFO) << "Write values";
  constexpr int kMinKey = 1;
  constexpr int kMaxKey = 100;
  for (int i = kMinKey; i <= kMaxKey; ++i) {
    ASSERT_OK(client::kv_table_test::WriteRow(&table_, session, i, -i));
  }

  Timestamp time(ASSERT_RESULT(WallClock()->Now()).time_point);

  LOG(INFO) << "Delete table";
  ASSERT_OK(client_->DeleteTable(client::kTableName));

  ASSERT_NOK(client::kv_table_test::WriteRow(&table_, session, kMinKey, 0));

  LOG(INFO) << "Restore schedule";
  ASSERT_OK(RestoreSnapshotSchedule(schedule_id, time));

  ASSERT_OK(table_.Open(client::kTableName, client_.get()));

  LOG(INFO) << "Reading rows";
  auto rows = ASSERT_RESULT(client::kv_table_test::SelectAllRows(&table_, session));
  LOG(INFO) << "Rows: " << AsString(rows);
  ASSERT_EQ(rows.size(), kMaxKey - kMinKey + 1);
  for (int i = kMinKey; i <= kMaxKey; ++i) {
    ASSERT_EQ(rows[i], -i);
  }

  // Wait for snapshot schedule retention time and verify that GC
  // for the table isn't initiated.
  SleepFor(2*retention);

  Timestamp time1(ASSERT_RESULT(WallClock()->Now()).time_point);

  LOG(INFO) << "Delete table again.";
  ASSERT_OK(client_->DeleteTable(client::kTableName));

  ASSERT_NOK(client::kv_table_test::WriteRow(&table_, session, kMinKey, 0));

  LOG(INFO) << "Restore schedule again.";
  ASSERT_OK(RestoreSnapshotSchedule(schedule_id, time1));

  ASSERT_OK(table_.Open(client::kTableName, client_.get()));

  LOG(INFO) << "Reading rows again.";
  rows = ASSERT_RESULT(client::kv_table_test::SelectAllRows(&table_, session));
  LOG(INFO) << "Rows: " << AsString(rows);
  ASSERT_EQ(rows.size(), kMaxKey - kMinKey + 1);
  for (int i = kMinKey; i <= kMaxKey; ++i) {
    ASSERT_EQ(rows[i], -i);
  }

  // Write and verify the extra row.
  constexpr int kExtraKey = kMaxKey + 1;
  ASSERT_OK(client::kv_table_test::WriteRow(&table_, session, kExtraKey, -kExtraKey));
  auto extra_value = ASSERT_RESULT(client::kv_table_test::SelectRow(&table_, session, kExtraKey));
  ASSERT_EQ(extra_value, -kExtraKey);
}

class YbAdminSnapshotConsistentRestoreTest : public YbAdminSnapshotScheduleTest {
 public:
  // Suppresses the base class flags; keep the defaults.
  std::vector<std::string> ExtraTSFlags() override { return {}; }

  // Under TSAN, pthread_create on the master leader can stall for ~12s around snapshot completion,
  // starving raft heartbeats. Tolerate that without a master leader change, which would abort the
  // in-flight restore. Raise the heartbeat interval rather than the missed-periods count, since the
  // cluster appends its own sanitizer value for the latter after these flags.
  std::vector<std::string> ExtraMasterFlags() override {
    auto flags = YbAdminSnapshotScheduleTest::ExtraMasterFlags();
    flags.push_back("--raft_heartbeat_interval_ms=2000");
    flags.push_back("--leader_lease_duration_ms=6000");
    return flags;
  }
};

Status WaitWrites(int num, std::atomic<int>* current) {
  auto stop = current->load() + num;
  return WaitFor([current, stop] { return current->load() >= stop; },
                 20s, Format("Wait $0 ($1) writes", stop, num));
}

YB_DEFINE_ENUM(KeyState, (kNone)(kMissing)(kBeforeMissing)(kAfterMissing));

// Check that restoration is consistent across tablets.
// Concurrently write keys and store event stream, i.e when we started or finished to write key.
// After restore we fetch all keys and see what keys were removed during restore.
// So for each such key we could find what keys were written strictly before it,
// i.e. before restore. Or strictly after, i.e. after restore.
// Then we check that key is not marked as before and after restore simultaneously.
TEST_F_EX(YbAdminSnapshotScheduleTest, ConsistentRestore, YbAdminSnapshotConsistentRestoreTest) {
  auto schedule_id = ASSERT_RESULT(PrepareCql());

  auto conn = ASSERT_RESULT(CqlConnect(client::kTableName.namespace_name()));

  ASSERT_OK(conn.ExecuteQuery("CREATE TABLE test_table (k1 INT PRIMARY KEY)"));

  struct EventData {
    int key;
    bool finished;
  };

  std::atomic<int> written{0};
  TestThreadHolder thread_holder;

  std::vector<EventData> events;

  thread_holder.AddThreadFunctor([&conn, &written, &events, &stop = thread_holder.stop_flag()] {
    auto prepared = ASSERT_RESULT(conn.Prepare("INSERT INTO test_table (k1) VALUES (?)"));
    std::vector<std::pair<int, CassandraFuture>> futures;
    int key = 0;
    constexpr int kBlock = 10;
    while (!stop.load() || !futures.empty()) {
      auto filter = [&events, &written](auto& key_and_future) {
        if (!key_and_future.second.Ready()) {
          return false;
        }
        auto write_status = key_and_future.second.Wait();
        if (write_status.ok()) {
          events.push_back(EventData{.key = key_and_future.first, .finished = true});
          ++written;
        } else {
          LOG(WARNING) << "Write failed: " << write_status;
        }
        return true;
      };
      ASSERT_NO_FATALS(EraseIf(filter, &futures));
      if (futures.size() < kBlock && !stop.load()) {
        auto write_key = ++key;
        auto stmt = prepared.Bind();
        stmt.Bind(0, write_key);
        futures.emplace_back(write_key, conn.ExecuteGetFuture(stmt));
        events.push_back(EventData{.key = write_key, .finished = false});
      }
      std::this_thread::sleep_for(10ms);
    }
  });

  {
    auto se = ScopeExit([&thread_holder] {
      thread_holder.Stop();
    });
    ASSERT_OK(WaitWrites(50, &written));

    Timestamp time(ASSERT_RESULT(WallClock()->Now()).time_point);

    ASSERT_OK(WaitWrites(10, &written));

    ASSERT_OK(RestoreSnapshotSchedule(schedule_id, time));

    ASSERT_OK(WaitWrites(10, &written));
  }

  struct KeyData {
    KeyState state;
    ssize_t start = -1;
    ssize_t finish = -1;
    ssize_t set_by = -1;
  };

  std::vector<KeyData> keys;

  for (;;) {
    keys.clear();
    auto result = conn.ExecuteWithResult("SELECT * FROM test_table");
    if (!result.ok()) {
      LOG(WARNING) << "Select failed: " << result.status();
      continue;
    }

    auto iter = result->CreateIterator();
    while (iter.Next()) {
      auto row = iter.Row();
      int key = row.Value(0).As<int32_t>();
      keys.resize(std::max<size_t>(keys.size(), key + 1), {.state = KeyState::kMissing});
      keys[key].state = KeyState::kNone;
    }
    break;
  }

  for (size_t i = 0; i != events.size(); ++i) {
    auto& event = events[i];
    auto& key_data = keys[event.key];
    if (key_data.state == KeyState::kMissing) {
      (event.finished ? key_data.finish : key_data.start) = i;
    }
  }

  for (size_t key = 1; key != keys.size(); ++key) {
    if (keys[key].state != KeyState::kMissing || keys[key].finish == -1) {
      continue;
    }
    for (auto set_state : {KeyState::kBeforeMissing, KeyState::kAfterMissing}) {
      auto begin = set_state == KeyState::kBeforeMissing ? 0 : keys[key].finish + 1;
      auto end = set_state == KeyState::kBeforeMissing ? keys[key].start : events.size();
      for (size_t i = begin; i != end; ++i) {
        auto& event = events[i];
        if (keys[event.key].state == KeyState::kMissing ||
            (event.finished != (set_state == KeyState::kBeforeMissing))) {
          continue;
        }
        if (keys[event.key].state == KeyState::kNone) {
          keys[event.key].state = set_state;
          keys[event.key].set_by = key;
        } else if (keys[event.key].state != set_state) {
          FAIL() << "Key " << event.key << " already marked as " << keys[event.key].state
                 << ", while trying to set: " << set_state << " with " << key << ", prev set: "
                 << keys[event.key].set_by;
        }
      }
    }
  }
}

// Write multiple transactions and restore.
// Then check that we don't have partially applied transaction.
TEST_F_EX(YbAdminSnapshotScheduleTest, ConsistentTxnRestore, YbAdminSnapshotConsistentRestoreTest) {
  constexpr int kBatchSize = 10;
  auto schedule_id = ASSERT_RESULT(PrepareCql());

  auto conn = ASSERT_RESULT(CqlConnect(client::kTableName.namespace_name()));

  ASSERT_OK(conn.ExecuteQuery("CREATE TABLE test_table (k1 INT PRIMARY KEY)"
                              "WITH transactions = { 'enabled' : true }"));
  TestThreadHolder thread_holder;
  thread_holder.AddThreadFunctor([&stop = thread_holder.stop_flag(), &conn] {
    const int kConcurrency = 10;
    std::string expr = "BEGIN TRANSACTION ";
    for (ATTRIBUTE_UNUSED int i : Range(kBatchSize)) {
      expr += "INSERT INTO test_table (k1) VALUES (?); ";
    }
    expr += "END TRANSACTION;";
    auto prepared = ASSERT_RESULT(conn.Prepare(expr));
    int base = 0;
    std::vector<CassandraFuture> futures;
    while (!stop.load(std::memory_order_acquire)) {
      auto filter = [](CassandraFuture& future) {
        if (!future.Ready()) {
          return false;
        }
        auto status = future.Wait();
        // Restore rolls back the status tablet, aborting transactions in flight across it.
        if (!status.ok() && !status.IsTimedOut() &&
            status.ToString().find("aborted") == std::string::npos) {
          EXPECT_OK(status);
        }
        return true;
      };
      ASSERT_NO_FATALS(EraseIf(filter, &futures));
      if (futures.size() < kConcurrency) {
        auto stmt = prepared.Bind();
        for (int i : Range(kBatchSize)) {
          stmt.Bind(i, base + i);
        }
        base += kBatchSize;
        futures.push_back(conn.ExecuteGetFuture(stmt));
      }
    }
  });

  std::this_thread::sleep_for(250ms);

  Timestamp time(ASSERT_RESULT(WallClock()->Now()).time_point);

  std::this_thread::sleep_for(250ms);

  ASSERT_OK(RestoreSnapshotSchedule(schedule_id, time));

  thread_holder.WaitAndStop(250ms);

  std::vector<int> keys;
  for (;;) {
    keys.clear();
    auto result = conn.ExecuteWithResult("SELECT * FROM test_table");
    if (!result.ok()) {
      LOG(WARNING) << "Select failed: " << result.status();
      continue;
    }

    auto iter = result->CreateIterator();
    while (iter.Next()) {
      auto row = iter.Row();
      int key = row.Value(0).As<int32_t>();
      keys.push_back(key);
    }
    break;
  }

  std::sort(keys.begin(), keys.end());
  // Check that we have whole batches only.
  // Actually this check is little bit relaxed, but it is enough to catch the bug.
  for (size_t i : Range(keys.size())) {
    ASSERT_EQ(keys[i] % kBatchSize, i % kBatchSize)
        << "i: " << i << ", key: " << keys[i] << ", batch: "
        << AsString(RangeOfSize<size_t>((i / kBatchSize - 1) * kBatchSize, kBatchSize * 3)[keys]);
  }
}

// Tests that DDLs are blocked during restore.
TEST_F_EX(YbAdminSnapshotScheduleTest, DDLsDuringRestore, YbAdminSnapshotConsistentRestoreTest) {
  auto schedule_id = ASSERT_RESULT(PrepareCql());

  auto conn = ASSERT_RESULT(CqlConnect(client::kTableName.namespace_name()));

  ASSERT_OK(conn.ExecuteQuery("CREATE TABLE test_table (k1 INT PRIMARY KEY)"));
  ASSERT_OK(conn.ExecuteQuery("INSERT INTO test_table (k1) VALUES (1)"));

  Timestamp time(ASSERT_RESULT(WallClock()->Now()).time_point);
  LOG(INFO) << "Created table test_table";

  // Drop the table.
  ASSERT_OK(conn.ExecuteQuery("DROP TABLE test_table"));
  LOG(INFO) << "Dropped table test_table";

  // Introduce a delay between catalog patching and loading into memory.
  ASSERT_OK(cluster_->SetFlagOnMasters("TEST_delay_sys_catalog_reload_secs", "4"));

  // Now start restore.
  auto restoration_id = ASSERT_RESULT(StartRestoreSnapshotSchedule(schedule_id, time));
  LOG(INFO) << "Restored sys catalog metadata";

  // Issue DDLs in-between.
  ASSERT_OK(conn.ExecuteQuery("CREATE TABLE test_table2 (k1 INT PRIMARY KEY)"));
  ASSERT_OK(conn.ExecuteQuery("INSERT INTO test_table2 (k1) VALUES (1)"));
  LOG(INFO) << "Created table test_table2";

  ASSERT_OK(WaitRestorationDone(restoration_id, 40s));

  // Validate data.
  auto out = ASSERT_RESULT(conn.ExecuteAndRenderToString("SELECT * from test_table"));
  LOG(INFO) << "test_table entry: " << out;
  ASSERT_EQ(out, "1");

  out = ASSERT_RESULT(conn.ExecuteAndRenderToString("SELECT * from test_table2"));
  LOG(INFO) << "test_table2 entry: " << out;
  ASSERT_EQ(out, "1");
}

class YbAdminSnapshotConsistentRestoreFailoverTest : public YbAdminSnapshotScheduleTest {
 public:
  std::vector<std::string> ExtraMasterFlags() override {
    return { "--TEST_skip_sending_restore_finished=true" };
  }
};

TEST_F_EX(YbAdminSnapshotScheduleTest, ConsistentRestoreFailover,
          YbAdminSnapshotConsistentRestoreFailoverTest) {
  auto schedule_id = ASSERT_RESULT(PrepareCql());
  auto conn = ASSERT_RESULT(CqlConnect(client::kTableName.namespace_name()));

  ASSERT_OK(conn.ExecuteQuery("CREATE TABLE test_table (k1 INT PRIMARY KEY)"));
  auto expr = "INSERT INTO test_table (k1) VALUES ($0)";
  ASSERT_OK(conn.ExecuteQueryFormat(expr, 1));

  Timestamp time(ASSERT_RESULT(WallClock()->Now()).time_point);

  ASSERT_OK(conn.ExecuteQueryFormat(expr, 2));

  auto restoration_id = ASSERT_RESULT(StartRestoreSnapshotSchedule(schedule_id, time));

  ASSERT_OK(WaitRestorationDone(restoration_id, 40s));

  // Tablets accept writes only after completion is persisted, so the new leader must not re-run
  // the restoration and wipe this row.
  ASSERT_OK(WaitFor([&conn, expr]() -> Result<bool> {
    return conn.ExecuteQueryFormat(expr, 3).ok();
  }, 30s, "Insert after restoration"));

  for (auto* master : cluster_->master_daemons()) {
    master->Shutdown();
    ASSERT_OK(master->Restart());
  }

  // A different key, so that losing row 3 is not hidden by re-inserting it.
  ASSERT_OK(WaitFor([&conn, expr]() -> Result<bool> {
    return conn.ExecuteQueryFormat(expr, 4).ok();
  }, 30s, "Insert after master restart"));

  auto rows = ASSERT_RESULT(conn.ExecuteAndRenderToString("SELECT * FROM test_table"));
  // Rows come in hash order.
  std::vector<std::string> keys = strings::Split(rows, ";");
  std::sort(keys.begin(), keys.end());
  ASSERT_EQ(keys, (std::vector<std::string>{"1", "3", "4"})) << rows;
}

// Masters are restarted after the restoration finished on all tablets, but before its completion
// was written to sys catalog. The new leader re-runs the restoration, so tablets must not accept
// writes before that.
TEST_F(YbAdminSnapshotScheduleTest, ConsistentRestoreFailoverBeforeCompletionPersisted) {
  auto schedule_id = ASSERT_RESULT(PrepareCql());
  auto conn = ASSERT_RESULT(CqlConnect(client::kTableName.namespace_name()));

  ASSERT_OK(conn.ExecuteQuery("CREATE TABLE test_table (k1 INT PRIMARY KEY)"));
  auto expr = "INSERT INTO test_table (k1) VALUES ($0)";
  ASSERT_OK(conn.ExecuteQueryFormat(expr, 1));

  Timestamp time(ASSERT_RESULT(WallClock()->Now()).time_point);

  ASSERT_OK(conn.ExecuteQueryFormat(expr, 2));

  // Set at runtime, so restarted masters do not have it.
  ASSERT_OK(cluster_->SetFlagOnMasters("TEST_skip_persisting_restore_complete", "true"));

  auto restoration_id = ASSERT_RESULT(StartRestoreSnapshotSchedule(schedule_id, time));

  ASSERT_OK(WaitRestorationDone(restoration_id, 40s));

  // Give tservers a few heartbeats to learn about a completion that was not persisted.
  SleepFor(5s * kTimeMultiplier);
  ASSERT_NOK(conn.ExecuteQueryFormat(expr, 3));

  for (auto* master : cluster_->master_daemons()) {
    master->Shutdown();
    ASSERT_OK(master->Restart());
  }

  // Tablets reject writes until the new leader re-runs the restoration and persists completion.
  // The timeout covers master election, the re-run, and client retries of rejected inserts.
  ASSERT_OK(WaitFor([&conn, expr]() -> Result<bool> {
    auto status = conn.ExecuteQueryFormat(expr, 3);
    if (!status.ok()) {
      LOG(INFO) << "Insert failed: " << status;
      return false;
    }
    return true;
  }, 120s * kTimeMultiplier, "Insert after restoration"));

  auto rows = ASSERT_RESULT(conn.ExecuteAndRenderToString("SELECT * FROM test_table"));
  ASSERT_EQ(rows, "1;3");
}

TEST_F(YbAdminSnapshotScheduleTest, DropKeyspaceAndSchedule) {
  auto schedule_id = ASSERT_RESULT(PrepareCql(kInterval, kInterval + 1s));
  auto conn = ASSERT_RESULT(CqlConnect(client::kTableName.namespace_name()));
  ASSERT_OK(conn.ExecuteQuery(
      "CREATE TABLE test_table (key INT PRIMARY KEY, value TEXT) "
      "WITH transactions = { 'enabled' : true }"));

  ASSERT_OK(conn.ExecuteQuery("INSERT INTO test_table (key, value) VALUES (1, 'before')"));
  Timestamp time(ASSERT_RESULT(WallClock()->Now()).time_point);
  ASSERT_OK(conn.ExecuteQuery("INSERT INTO test_table (key, value) VALUES (1, 'after')"));
  ASSERT_OK(RestoreSnapshotSchedule(schedule_id, time));
  auto res = ASSERT_RESULT(conn.FetchValue<std::string>("SELECT value FROM test_table"));
  ASSERT_EQ(res, "before");
  ASSERT_OK(conn.ExecuteQuery("DROP TABLE test_table"));
  // Wait until table completely removed, because of schedule retention.
  std::this_thread::sleep_for(kInterval * 3);
  ASSERT_NOK(conn.ExecuteQuery(Format("DROP KEYSPACE $0", client::kTableName.namespace_name())));
  ASSERT_OK(DeleteSnapshotSchedule(schedule_id));
  ASSERT_OK(conn.ExecuteQuery(Format("DROP KEYSPACE $0", client::kTableName.namespace_name())));
}

TEST_F(YbAdminSnapshotScheduleTest, DeleteIndexOnRestore) {
  auto schedule_id = ASSERT_RESULT(PrepareCql(kInterval, kInterval * 4));

  auto conn = ASSERT_RESULT(CqlConnect(client::kTableName.namespace_name()));

  ASSERT_OK(conn.ExecuteQuery(
      "CREATE TABLE test_table (key INT PRIMARY KEY, value TEXT) "
      "WITH transactions = { 'enabled' : true }"));

  for (int i = 0; i != 3; ++i) {
    LOG(INFO) << "Iteration: " << i;
    ASSERT_OK(conn.ExecuteQuery("INSERT INTO test_table (key, value) VALUES (1, 'value')"));
    Timestamp time(ASSERT_RESULT(WallClock()->Now()).time_point);
    ASSERT_OK(conn.ExecuteQuery("CREATE UNIQUE INDEX test_table_idx ON test_table (value)"));
    std::this_thread::sleep_for(kInterval * 2);
    ASSERT_OK(RestoreSnapshotSchedule(schedule_id, time));
  }

  auto snapshots = ASSERT_RESULT(ListSnapshots());
  LOG(INFO) << "Snapshots:\n" << PrettyWriteRapidJsonToString(snapshots);
  const auto id = ASSERT_RESULT(GetMemberAsStr(snapshots[0], "id"));
  ASSERT_OK(WaitFor([this, &id]() -> Result<bool> {
    auto snapshots = VERIFY_RESULT(ListSnapshots());
    LOG(INFO) << "Snapshots:\n" << PrettyWriteRapidJsonToString(snapshots);
    const auto current_id = VERIFY_RESULT(GetMemberAsStr(snapshots[0], "id"));
    return current_id != id;
  }, kInterval * 3, "Wait first snapshot to be deleted"));
}

class YbAdminRestoreAfterSplitTest : public YbAdminSnapshotScheduleTest {
  std::vector<std::string> ExtraMasterFlags() override {
    return { "--snapshot_coordinator_cleanup_delay_ms=1000",
            "--snapshot_coordinator_poll_interval_ms=500",
            "--enable_automatic_tablet_splitting=false",
            "--enable_transactional_ddl_gc=false",
            "--leader_lease_duration_ms=6000",
            "--leader_failure_max_missed_heartbeat_periods=12"
            };
  }

  std::vector<std::string> ExtraTSFlags() override {
    return { "--cleanup_split_tablets_interval_sec=1",
             "--leader_lease_duration_ms=6000",
             "--leader_failure_max_missed_heartbeat_periods=12",
             "--retryable_request_timeout_secs=5" };
  }

 public:
  Status InsertBatch(CassandraSession* conn, int start, int end) {
    CassandraBatch batch(CassBatchType::CASS_BATCH_TYPE_LOGGED);
    std::string query = Format(
        "INSERT INTO $0 (key, value) VALUES (?, ?);", client::kTableName.table_name());
    auto prepared = VERIFY_RESULT(conn->Prepare(query));
    for (int i = start; i <= end; i++) {
      auto statement = prepared.Bind();
      statement.Bind(0, i);
      statement.Bind(1, Format("before$0", i));
      batch.Add(&statement);
    }
    RETURN_NOT_OK(conn->ExecuteBatch(batch));
    LOG(INFO) << "Inserted " << end-start+1 << " entries";
    return Status::OK();
  }

  Result<int> CreateTableAndInsertData(CassandraSession* conn, int num_rows) {
    RETURN_NOT_OK(conn->ExecuteQueryFormat(
        "CREATE TABLE $0 (key INT PRIMARY KEY, value TEXT) "
        "WITH tablets = 1 AND transactions = { 'enabled' : true }",
        client::kTableName.table_name()));

    // Insert enough data suitable for splitting.
    RETURN_NOT_OK(InsertBatch(conn, 0, num_rows - 1));
    return num_rows;
  }

  void SetRf1Flags() {
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_num_tablet_servers) = 1;
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_num_replicas) = 1;
  }

  Result<int> GetRowCount(CassandraSession* conn) {
    LOG(INFO) << "Reading rows";
    auto select_query = Format("SELECT count(*) FROM $0", client::kTableName.table_name());
    auto rows = VERIFY_RESULT(conn->ExecuteAndRenderToString(select_query));
    LOG(INFO) << "Found #rows " << rows;
    return stoi(rows);
  }
};

class YbAdminRestoreDuringSplit : public YbAdminRestoreAfterSplitTest {
 public:
  void SetDelayFlag(std::string delay_flag_name, bool set_on_master) {
    delay_flag_name_ = delay_flag_name;
    set_on_master_ = set_on_master;
  }

  Status RunTest(size_t expected_num_restored_tablets) {
    const int kNumRows = 10000;

    // Create exactly one tserver so that we only have to invalidate one cache.
    SetRf1Flags();

    auto schedule_id = VERIFY_RESULT(PrepareCql());

    auto conn = VERIFY_RESULT(CqlConnect(client::kTableName.namespace_name()));

    // Insert enough data to cause splitting.
    int i = VERIFY_RESULT(CreateTableAndInsertData(&conn, kNumRows));

    // Set pause split flag.
    if (set_on_master_) {
      RETURN_NOT_OK(cluster_->SetFlagOnMasters(delay_flag_name_, "true"));
    } else {
      RETURN_NOT_OK(cluster_->SetFlagOnTServers(delay_flag_name_, "true"));
    }

    RETURN_NOT_OK(test_admin_client_->SplitTablet(client::kTableName.namespace_name(),
                                                  client::kTableName.table_name()));

    // Sleep for a couple of seconds to ensure that we are in the phase
    // where operation is paused.
    SleepFor(MonoDelta::FromSeconds(2));

    // Capture restore time at a paused split.
    Timestamp time(VERIFY_RESULT(WallClock()->Now()).time_point);
    LOG(INFO) << "Restore time " << time.ToHumanReadableTime();

    // Let the split complete.
    if (set_on_master_) {
      RETURN_NOT_OK(cluster_->SetFlagOnMasters(delay_flag_name_, "false"));
    } else {
      RETURN_NOT_OK(cluster_->SetFlagOnTServers(delay_flag_name_, "false"));
    }

    // Inserting another row. This row should be absent after restoration.
    RETURN_NOT_OK(conn.ExecuteQueryFormat(
        "INSERT INTO $0 (key, value) VALUES ($1, 'after')",
        client::kTableName.table_name(), i));

    std::this_thread::sleep_for(kCleanupSplitTabletsInterval * 5);

    // Read data so that the partitions in the cache get updated to the
    // post-split values.
    int rows = VERIFY_RESULT(GetRowCount(&conn));
    if (rows != kNumRows + 1) {
      return STATUS_FORMAT(IllegalState, "Expected $0 rows, got $1 rows", kNumRows + 1, rows);
    }

    // There should be 2 tablets since we split 1 to 2.
    auto tablet_count = VERIFY_RESULT(GetTabletCount(test_admin_client_.get()));
    if (tablet_count != 2) {
      return STATUS_FORMAT(IllegalState, "Expected $0 tablets, got $1 tablets", 2, tablet_count);
    }

    // Perform a restoration.
    LOG(INFO) << "Restoring to time " << time.ToHumanReadableTime();
    RETURN_NOT_OK(RestoreSnapshotSchedule(schedule_id, time));

    // Verification stage.
    rows = VERIFY_RESULT(GetRowCount(&conn));
    if (rows != kNumRows) {
      return STATUS_FORMAT(IllegalState, "Expected $0 rows, got $1 rows", kNumRows, rows);
    }

    // Verify tablet count matches expectation.
    tablet_count = VERIFY_RESULT(GetTabletCount(test_admin_client_.get()));
    if (tablet_count != expected_num_restored_tablets) {
      return STATUS_FORMAT(IllegalState, "Expected $0 tablets, got $1 tablets",
                           expected_num_restored_tablets, tablet_count);
    }

    // Further inserts to the table should succeed.
    RETURN_NOT_OK(InsertBatch(&conn, kNumRows, kNumRows + 4));

    rows = VERIFY_RESULT(GetRowCount(&conn));
    if (rows != kNumRows + 5) {
      return STATUS_FORMAT(IllegalState, "Expected $0 rows, got $1 rows", kNumRows + 5, rows);
    }

    return Status::OK();
  }
 private:
  std::string delay_flag_name_;
  bool set_on_master_;
};

// Restore to a time just before split key is fetched by the master.
TEST_F(YbAdminRestoreDuringSplit, RestoreBeforeGetSplitKey) {
  SetDelayFlag("TEST_pause_tserver_get_split_key", /* set on master */ false);
  ASSERT_OK(RunTest(1 /* expected num tablets after restore */));
}

// Restore to a time after both the child tablets are registered by the master but
// before the SPLIT_OP is applied.
TEST_F(YbAdminRestoreDuringSplit, RestoreBeforeSplitOpIsApplied) {
  SetDelayFlag("TEST_pause_apply_tablet_split", /* set on master */ false);
  ASSERT_OK(RunTest(2 /* expected num tablets after restore */));
}

// Restore to a time after both the child tablets are running but the parent isn't
// hidden yet.
TEST_F(YbAdminRestoreDuringSplit, RestoreBeforeParentHidden) {
  const int kNumRows = 10000;

  // Create exactly one tserver so that we only have to invalidate one cache.
  SetRf1Flags();

  auto schedule_id = ASSERT_RESULT(PrepareCql());

  auto conn = ASSERT_RESULT(CqlConnect(client::kTableName.namespace_name()));

  // Insert enough data to cause splitting.
  ASSERT_RESULT(CreateTableAndInsertData(&conn, kNumRows));

  // Set flag to disable hiding parent.
  ASSERT_OK(cluster_->SetFlagOnTServers("TEST_skip_deleting_split_tablets", "true"));

  ASSERT_OK(test_admin_client_->SplitTabletAndWait(
      client::kTableName.namespace_name(), client::kTableName.table_name(),
      /* wait_for_parent_deletion */ false));

  // Restore time is after split completes but parent does not hide.
  Timestamp time(ASSERT_RESULT(WallClock()->Now()).time_point);
  LOG(INFO) << "Restore time " << time.ToHumanReadableTime();

  // Inserting rows. These should be absent after restoration.
  ASSERT_OK(InsertBatch(&conn, kNumRows, kNumRows + 4));

  // Read data so that the partitions in the cache get updated to the
  // post-split values.
  int rows = ASSERT_RESULT(GetRowCount(&conn));
  ASSERT_EQ(rows, kNumRows + 5);

  // There should be 2 tablets since we split 1 to 2.
  ASSERT_EQ(ASSERT_RESULT(GetTabletCount(test_admin_client_.get())), 2);

  // Set flag to enable hiding parent.
  ASSERT_OK(cluster_->SetFlagOnTServers("TEST_skip_deleting_split_tablets", "false"));

  // Perform a restoration.
  LOG(INFO) << "Restoring to time " << time.ToHumanReadableTime();
  ASSERT_OK(RestoreSnapshotSchedule(schedule_id, time));

  // Verification stage.
  rows = ASSERT_RESULT(GetRowCount(&conn));
  ASSERT_EQ(rows, kNumRows);

  // There should be 2 tablets.
  ASSERT_EQ(ASSERT_RESULT(GetTabletCount(test_admin_client_.get())), 2);

  // Further inserts to the table should succeed.
  ASSERT_OK(InsertBatch(&conn, kNumRows, kNumRows + 4));

  rows = ASSERT_RESULT(GetRowCount(&conn));
  ASSERT_EQ(rows, kNumRows + 5);
}

TEST_F_EX(YbAdminSnapshotScheduleTest, RestoreAfterSplit, YbAdminRestoreAfterSplitTest) {
  const int kNumRows = 10000;

  // Create exactly one tserver so that we only have to invalidate one cache.
  SetRf1Flags();

  auto schedule_id = ASSERT_RESULT(PrepareCql());

  auto conn = ASSERT_RESULT(CqlConnect(client::kTableName.namespace_name()));

  // Insert enough data to cause splitting.
  int i = ASSERT_RESULT(CreateTableAndInsertData(&conn, kNumRows));

  Timestamp time(ASSERT_RESULT(WallClock()->Now()).time_point);

  // This row should be absent after restoration.
  ASSERT_OK(conn.ExecuteQueryFormat(
      "INSERT INTO $0 (key, value) VALUES ($1, 'after')", client::kTableName.table_name(), i));

  ASSERT_OK(test_admin_client_->SplitTabletAndWait(
      client::kTableName.namespace_name(), client::kTableName.table_name(),
      /* wait_for_parent_deletion */ true));

  // Read data so that the partitions in the cache get updated to the
  // post-split values.
  int rows = ASSERT_RESULT(GetRowCount(&conn));
  ASSERT_EQ(rows, kNumRows + 1);

  // There should be 2 tablets since we split 1 to 2.
  ASSERT_EQ(ASSERT_RESULT(GetTabletCount(test_admin_client_.get())), 2);

  // Perform a restoration.
  ASSERT_OK(RestoreSnapshotSchedule(schedule_id, time));

  rows = ASSERT_RESULT(GetRowCount(&conn));
  ASSERT_EQ(rows, kNumRows);

  // There should be 1 tablet. The split children should have been deleted.
  ASSERT_EQ(ASSERT_RESULT(GetTabletCount(test_admin_client_.get())), 1);
  ASSERT_EQ(ASSERT_RESULT(GetTabletCount(test_admin_client_.get(), IncludeInactive::kTrue)), 1);

  // Further inserts to the table should succeed.
  ASSERT_OK(InsertBatch(&conn, kNumRows, kNumRows + 4));

  rows = ASSERT_RESULT(GetRowCount(&conn));
  ASSERT_EQ(rows, kNumRows + 5);
}

TEST_F_EX(YbAdminSnapshotScheduleTest, VerifyRestoreWithDeletedTablets,
          YbAdminRestoreAfterSplitTest) {
  const int kNumRows = 10000;

  // Create exactly one tserver so that we only have to invalidate one cache.
  SetRf1Flags();

  auto schedule_id = ASSERT_RESULT(PrepareCql());

  auto conn = ASSERT_RESULT(CqlConnect(client::kTableName.namespace_name()));

  // Insert enough data to cause to splitting.
  ASSERT_RESULT(CreateTableAndInsertData(&conn, kNumRows));

  ASSERT_OK(test_admin_client_->SplitTabletAndWait(
      client::kTableName.namespace_name(), client::kTableName.table_name(),
      /* wait_for_parent_deletion */ true));

  // Read data so that the partitions in the cache get updated to the
  // post-split values.
  int rows = ASSERT_RESULT(GetRowCount(&conn));
  ASSERT_EQ(rows, kNumRows);

  // There should be 2 tablets since we split 1 to 2.
  ASSERT_EQ(ASSERT_RESULT(GetTabletCount(test_admin_client_.get())), 2);

  Timestamp time(ASSERT_RESULT(WallClock()->Now()).time_point);

  // These rows will be undone post restore.
  ASSERT_OK(InsertBatch(&conn, kNumRows, kNumRows + 4));

  // Perform a restoration.
  ASSERT_OK(RestoreSnapshotSchedule(schedule_id, time));

  LOG(INFO) << "Reading rows after restoration";
  rows = ASSERT_RESULT(GetRowCount(&conn));
  ASSERT_EQ(rows, kNumRows);

  ASSERT_EQ(ASSERT_RESULT(GetTabletCount(test_admin_client_.get())), 2);

  // Further inserts to the table should succeed.
  ASSERT_OK(InsertBatch(&conn, kNumRows, kNumRows + 4));

  rows = ASSERT_RESULT(GetRowCount(&conn));
  ASSERT_EQ(rows, kNumRows + 5);
}

TEST_F(YbAdminRestoreAfterSplitTest, TestRestoreUncompactedChildTabletAndSplit) {
  SetRf1Flags();
  auto schedule_id = ASSERT_RESULT(PrepareCql());
  // Skip the post split compaction so we can force the snapshot used to restore from to include the
  // pre-compaction data of the child tablets.
  ASSERT_OK(cluster_->SetFlagOnTServers("TEST_skip_post_split_compaction", "true"));
  auto conn = ASSERT_RESULT(CqlConnect(client::kTableName.namespace_name()));
  ASSERT_RESULT(CreateTableAndInsertData(&conn, 500));
  auto table_name = ASSERT_RESULT(test_admin_client_->GetTableName(
      client::kTableName.namespace_name(), client::kTableName.table_name()));
  auto tablets = ASSERT_RESULT(test_admin_client_->GetTabletLocations(table_name));
  ASSERT_EQ(tablets.size(), 1);
  ASSERT_OK(test_admin_client_->SplitTabletAndWait(
      table_name, /* wait_for_parent_deletion */ false, tablets[0].tablet_id()));
  tablets = ASSERT_RESULT(test_admin_client_->GetTabletLocations(table_name));
  ASSERT_EQ(tablets.size(), 2);
  Timestamp time(ASSERT_RESULT(WallClock()->Now()).time_point);
  // Create a snapshot to ensure the snapshot we restore to has the child tablets uncompacted.
  ASSERT_RESULT(test_admin_client_->CreateSnapshotAndWait(
      ASSERT_RESULT(SnapshotScheduleId::FromString(schedule_id))));
  // Read data so that the partitions in the cache get updated to the
  // post-split values.
  ASSERT_EQ(ASSERT_RESULT(GetRowCount(&conn)), 500);
  // Delete a row so the restore has some work to do.
  ASSERT_OK(conn.ExecuteQueryFormat(
      "DELETE FROM $0.$1 where key = $2", client::kTableName.namespace_name(),
      client::kTableName.table_name(), "1"));
  ASSERT_EQ(499, ASSERT_RESULT(GetRowCount(&conn)));
  // Force a compaction and wait for the child tablets to be fully compacted.
  ASSERT_OK(CompactTablets(cluster_.get(), 300s * kTimeMultiplier));
  for (const auto& tablet : tablets) {
    const auto leader_idx = ASSERT_RESULT(cluster_->GetTabletLeaderIndex(tablet.tablet_id()));
    ASSERT_OK(test_admin_client_->WaitForTabletPostSplitCompacted(leader_idx, tablet.tablet_id()));
  }
  // Reset the flag so we compact the children after the restore.
  ASSERT_OK(cluster_->SetFlagOnTServers("TEST_skip_post_split_compaction", "false"));
  ASSERT_OK(RestoreSnapshotSchedule(schedule_id, time));
  ASSERT_EQ(500, ASSERT_RESULT(GetRowCount(&conn)));
  tablets = ASSERT_RESULT(test_admin_client_->GetTabletLocations(table_name));
  ASSERT_EQ(tablets.size(), 2);
  for (const auto& tablet : tablets) {
    const auto leader_idx = ASSERT_RESULT(cluster_->GetTabletLeaderIndex(tablet.tablet_id()));
    ASSERT_OK(test_admin_client_->WaitForTabletPostSplitCompacted(leader_idx, tablet.tablet_id()));
  }
  // Try to split the first tablet to sanity check it was compacted after the restore.
  ASSERT_OK(test_admin_client_->SplitTabletAndWait(
      table_name, /* wait_for_parent_deletion */ false, tablets[0].tablet_id()));
  // SplitTablet does most work asynchronously, so sanity check the tablet count here.
  ASSERT_EQ(ASSERT_RESULT(GetTabletCount(test_admin_client_.get())), 3);
}

TEST_F(YbAdminRestoreAfterSplitTest, SplitTabletTwice) {
  const int kNumRows = 10000;

  // Create exactly one tserver so that we only have to invalidate one cache.
  SetRf1Flags();

  auto schedule_id = ASSERT_RESULT(PrepareCql());

  auto conn = ASSERT_RESULT(CqlConnect(client::kTableName.namespace_name()));

  // Insert enough data to cause splitting.
  ASSERT_RESULT(CreateTableAndInsertData(&conn, kNumRows));
  auto original_tablets =
      ASSERT_RESULT(GetTablets(test_admin_client_.get(), IncludeInactive::kTrue));
  ASSERT_EQ(original_tablets.size(), 1);
  LOG(INFO) << "Grandparent tablet is: " << original_tablets[0].tablet_id();

  Timestamp time(ASSERT_RESULT(WallClock()->Now()).time_point);

  ASSERT_OK(test_admin_client_->SplitTabletAndWait(
      client::kTableName.namespace_name(), client::kTableName.table_name(),
      /* wait_for_parent_deletion */ true));

  // Read data so that the partitions in the cache get updated to the
  // post-split values.
  int rows = ASSERT_RESULT(GetRowCount(&conn));
  ASSERT_EQ(rows, kNumRows);

  // There should be 2 tablets since we split 1 to 2.
  auto tablets = ASSERT_RESULT(GetTablets(test_admin_client_.get(), IncludeInactive::kTrue));

  auto parent_tablet = tablets[0];
  LOG(INFO) << "Splitting parent tablet " << parent_tablet.tablet_id();
  ASSERT_OK(test_admin_client_->SplitTabletAndWait(
      client::kTableName.namespace_name(), client::kTableName.table_name(),
      /* wait_for_parent_deletion */ true, parent_tablet.tablet_id()));

  // Perform a restoration.
  LOG(INFO) << "First restore";
  ASSERT_OK(RestoreSnapshotSchedule(schedule_id, time));

  rows = ASSERT_RESULT(GetRowCount(&conn));
  ASSERT_EQ(rows, kNumRows);

  // There should be 1 tablet. The split children should have been deleted.
  auto tablets_after_restore =
      ASSERT_RESULT(GetTablets(test_admin_client_.get(), IncludeInactive::kTrue));
  LOG(INFO) << "After restore we have " << tablets_after_restore.size() << " tablets";
  for (const auto& tablet : tablets_after_restore) {
    LOG(INFO) << "After restore we have " << tablet.tablet_id();
  }
  ASSERT_EQ(tablets_after_restore.size(), 1);

  auto original_tablet = original_tablets[0];
  ASSERT_OK(test_admin_client_->SplitTabletAndWait(
      client::kTableName.namespace_name(), client::kTableName.table_name(),
      /* wait_for_parent_deletion */ true, original_tablet.tablet_id()));
  auto tablets_after_final_split =
      ASSERT_RESULT(GetTablets(test_admin_client_.get(), IncludeInactive::kTrue));
  LOG(INFO) << Format("Tablets post final split:");
  for (const auto& tablet : tablets_after_final_split) {
    LOG(INFO) << "Tablet id: " << tablet.tablet_id();
  }
  ASSERT_OK(client_->DeleteTable(client::kTableName));
  ASSERT_OK(cluster_->StepDownMasterLeaderAndWaitForNewLeader());
}

TEST_F(YbAdminRestoreDuringSplit, VerifyParentNotHiddenPostRestore) {
  const int kNumRows = 10000;

  // Create exactly one tserver so that we only have to invalidate one cache.
  SetRf1Flags();

  auto schedule_id = ASSERT_RESULT(PrepareCql());

  auto conn = ASSERT_RESULT(CqlConnect(client::kTableName.namespace_name()));

  // Insert enough data to cause splitting.
  ASSERT_RESULT(CreateTableAndInsertData(&conn, kNumRows));

  // Restore should unhide the parent and hide both the children.
  Timestamp time(ASSERT_RESULT(WallClock()->Now()).time_point);
  LOG(INFO) << "Restore time " << time.ToHumanReadableTime();

  ASSERT_OK(test_admin_client_->SplitTabletAndWait(
      client::kTableName.namespace_name(), client::kTableName.table_name(),
      /* wait_for_parent_deletion */ true));
  LOG(INFO) << "Done splitting";

  // Read data so that the partitions in the cache get updated to the
  // post-split values.
  int rows = ASSERT_RESULT(GetRowCount(&conn));
  ASSERT_EQ(rows, kNumRows);

  // These should be absent after restoration.
  ASSERT_OK(InsertBatch(&conn, kNumRows, kNumRows + 4));
  LOG(INFO) << "Inserted " << kNumRows + 5 << " entries";

  rows = ASSERT_RESULT(GetRowCount(&conn));
  ASSERT_EQ(rows, kNumRows + 5);

  // There should be 2 tablets since we split 1 to 2.
  ASSERT_EQ(ASSERT_RESULT(GetTabletCount(test_admin_client_.get())), 2);

  // Set flag to delay tablet split metadata restore.
  ASSERT_OK(cluster_->SetFlagOnTServers("TEST_delay_tablet_split_metadata_restore_secs", "2"));

  // Perform a restoration.
  LOG(INFO) << "Restoring to time " << time.ToHumanReadableTime();
  ASSERT_OK(RestoreSnapshotSchedule(schedule_id, time));

  // Verification stage.
  rows = ASSERT_RESULT(GetRowCount(&conn));
  ASSERT_EQ(rows, kNumRows);

  // There should be 1 tablet.
  ASSERT_EQ(ASSERT_RESULT(GetTabletCount(test_admin_client_.get())), 1);

  // Further inserts to the table should succeed.
  ASSERT_OK(InsertBatch(&conn, kNumRows, kNumRows + 4));

  rows = ASSERT_RESULT(GetRowCount(&conn));
  ASSERT_EQ(rows, kNumRows + 5);
}

class YbAdminSnapshotScheduleAutoSplitting : public YbAdminSnapshotScheduleTestWithYsql {
  std::vector<std::string> ExtraMasterFlags() override {
    return { "--snapshot_coordinator_cleanup_delay_ms=1000",
            "--snapshot_coordinator_poll_interval_ms=500",
            "--enable_automatic_tablet_splitting=true",
            "--tablet_split_low_phase_size_threshold_bytes=13421",
            "--tablet_split_low_phase_shard_count_per_node=16"
    };
  }
  std::vector<std::string> ExtraTSFlags() override {
    return { "--yb_num_shards_per_tserver=1" };
  }

 public:

  Status InsertDataForSplitting(pgwrapper::PGConn* conn, int num_rows = 5000) {
    std::string value =
      "Engineering has existed since ancient times, when humans devised inventions"
      " such as the wedge, lever, wheel and pulley, etc. "
      "The term engineering is derived from the word engineer, which itself dates"
      " back to the 14th century when an engineer referred to a constructor of"
      " military engines. "
      "In this context, now obsolete, an engine referred to a military machine i.e."
      ", a mechanical contraption used in war Notable examples of the obsolete usage"
      " which have survived to the present day are military engineering corps. "
      "The word engine itself is of even older origin, ultimately deriving from the Latin"
      " ingenium meaning innate quality, especially mental power, hence a clever invention. "
      "Later, as the design of civilian structures, such as bridges and buildings,"
      " matured as a technical discipline, the term civil engineering entered the"
      " lexicon as a way to distinguish between those specializing in the construction of"
      " such non-military projects and those involved in the discipline of military"
      " engineering. ";
    std::string query = "INSERT INTO $0 SELECT generate_series($1, $2), '$3'";
    // Batch insert using generate_series.
    RETURN_NOT_OK(conn->ExecuteFormat(
        query, client::kTableName.table_name(), 1, num_rows, value));
    LOG(INFO) << "Inserted " << num_rows << " data";
    return Status::OK();
  }

  Result<bool> VerifyData(pgwrapper::PGConn* conn, size_t prev_tablets_count) {
    auto select_query = Format(
        "SELECT count(*) FROM $0", client::kTableName.table_name());
    auto rows = VERIFY_RESULT(conn->FetchRow<pgwrapper::PGUint64>(select_query));
    LOG(INFO) << "Found #rows " << rows;
    if (rows != 1) {
      return false;
    }

    select_query = Format(
        "SELECT value FROM $0 WHERE key=0", client::kTableName.table_name());
    auto val = VERIFY_RESULT(conn->FetchRow<std::string>(select_query));
    LOG(INFO) << "key = 0, Value = " << val;
    if(val != "after") {
      return false;
    }

    return true;
  }

  // Until the catalog version bumped by the restore reaches the tserver, reads can still go to
  // split children that the restore removed but that are not deleted yet.
  Status WaitForRestoredData(pgwrapper::PGConn* conn, size_t prev_tablets_count) {
    return LoggedWaitFor([this, conn, prev_tablets_count]() -> Result<bool> {
      auto res = VerifyData(conn, prev_tablets_count);
      if (!res.ok()) {
        LOG(INFO) << "Verify data failed: " << res.status();
        return false;
      }
      return *res;
    }, 10s * kTimeMultiplier, "Wait for restored data");
  }
};

TEST_F_EX(
    YbAdminSnapshotScheduleTest, SplitDisabledDuringRestore,
    YbAdminSnapshotScheduleAutoSplitting) {
  auto schedule_id = ASSERT_RESULT(PreparePg());

  auto conn = ASSERT_RESULT(PgConnect(client::kTableName.namespace_name()));

  ASSERT_OK(conn.ExecuteFormat(
      "CREATE TABLE $0 (key INT PRIMARY KEY, value TEXT) "
      "SPLIT INTO 3 tablets",
      client::kTableName.table_name()));

  // Only this row should be present after restoration.
  ASSERT_OK(conn.ExecuteFormat(
      "INSERT INTO $0 (key, value) VALUES ($1, 'after')", client::kTableName.table_name(), 0));

  auto prev_tablets_count = ASSERT_RESULT(GetTabletCount(test_admin_client_.get()));
  LOG(INFO) << prev_tablets_count << " tablets present before restore";

  Timestamp time = ASSERT_RESULT(GetCurrentTime());

  // Insert enough data conducive to splitting.
  ASSERT_OK(InsertDataForSplitting(&conn));
  LOG(INFO) << "Inserted 5000 rows";

  // Perform a restoration.
  ASSERT_OK(RestoreSnapshotSchedule(schedule_id, time));

  LOG(INFO) << "Reading rows after restoration";
  ASSERT_OK(WaitForRestoredData(&conn, prev_tablets_count));

  // Note down the time and perform a restore again.
  Timestamp time2(ASSERT_RESULT(WallClock()->Now()).time_point);

  // Insert enough data conducive to splitting.
  ASSERT_OK(InsertDataForSplitting(&conn));
  LOG(INFO) << "Inserted 5000 rows again";

  // Perform a restoration.
  ASSERT_OK(RestoreSnapshotSchedule(schedule_id, time2));

  LOG(INFO) << "Reading rows after restoration the second time";
  ASSERT_OK(WaitForRestoredData(&conn, prev_tablets_count));
}

TEST_F_EX(
    YbAdminSnapshotScheduleTest, DeadlockWithSplitting,
    YbAdminSnapshotScheduleAutoSplitting) {
  // Create an aggressive snapshot schedule that takes a snapshot every second.
  auto schedule_id = ASSERT_RESULT(
      PreparePg(YsqlColocationConfig::kNotColocated, 1s /* interval */, 6s /* retention */));

  auto conn = ASSERT_RESULT(PgConnect(client::kTableName.namespace_name()));

  ASSERT_OK(conn.ExecuteFormat(
      "CREATE TABLE $0 (key INT PRIMARY KEY, value TEXT) "
      "SPLIT INTO 3 tablets",
      client::kTableName.table_name()));

  // Only this row should be present after restoration.
  ASSERT_OK(conn.ExecuteFormat(
      "INSERT INTO $0 (key, value) VALUES ($1, 'after')", client::kTableName.table_name(), 0));

  auto prev_tablets_count = ASSERT_RESULT(GetTabletCount(test_admin_client_.get()));
  LOG(INFO) << prev_tablets_count << " tablets present before restore";

  // Splitting should be delayed for 2 secs with the lock held. At least one snapshot
  // should take place since the frequency is 1 every second.
  ASSERT_OK(cluster_->SetFlagOnMasters("TEST_delay_split_registration_secs", "2"));

  // Insert enough data conducive to splitting.
  ASSERT_OK(InsertDataForSplitting(&conn, 15000));
  LOG(INFO) << "Inserted 15000 rows";

  // Now split and wait for them. If deadlocked this should time out.
  ASSERT_OK(WaitFor(
      [this, prev_tablets_count]() -> Result<bool> {
        auto tablets_count = VERIFY_RESULT(GetTabletCount(test_admin_client_.get()));
        LOG(INFO) << tablets_count << " tablets thus far after inserting 5000 rows";
        return tablets_count >= prev_tablets_count + 5;
      },
      120s, "Wait for tablets to be split"));
}

TEST_F_EX(YbAdminSnapshotScheduleTest, CacheRefreshOnNewConnection,
          YbAdminSnapshotScheduleAutoSplitting) {
  // Setup an RF1 so that we are only dealing with one tserver and its cache.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_num_tablet_servers) = 1;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_num_replicas) = 1;

  auto schedule_id = ASSERT_RESULT(PreparePg());

  auto conn = ASSERT_RESULT(PgConnect(client::kTableName.namespace_name()));

  ASSERT_OK(conn.ExecuteFormat(
      "CREATE TABLE $0 (key INT PRIMARY KEY, value TEXT) "
      "SPLIT INTO 1 tablets",
      client::kTableName.table_name()));

  // Only this row should be present after restoration.
  ASSERT_OK(conn.ExecuteFormat(
      "INSERT INTO $0 (key, value) VALUES ($1, 'after')",
      client::kTableName.table_name(), 0));

  auto prev_tablets_count = ASSERT_RESULT(GetTabletCount(test_admin_client_.get()));
  LOG(INFO) << prev_tablets_count << " tablets present before restore";

  Timestamp time = ASSERT_RESULT(GetCurrentTime());

  // Insert enough data conducive to splitting.
  ASSERT_OK(InsertDataForSplitting(&conn));
  LOG(INFO) << "Inserted 5000 rows";

  // Wait for at least one round of splitting.
  ASSERT_OK(WaitFor(
      [this]() -> Result<bool> {
        auto tablets_count = VERIFY_RESULT(GetTabletCount(test_admin_client_.get()));
        LOG(INFO) << tablets_count << " tablets thus far after inserting 5000 rows";
        return tablets_count >= 2;
      },
      120s, "Wait for tablets to be split"));

  // Read data so that cache gets updated to latest partitions.
  auto select_query = Format(
       "SELECT count(*) FROM $0", client::kTableName.table_name());
  auto rows = ASSERT_RESULT(conn.FetchRow<pgwrapper::PGUint64>(select_query));
  LOG(INFO) << "Found #rows " << rows;
  ASSERT_EQ(rows, 5001);

  // Perform a restoration.
  ASSERT_OK(RestoreSnapshotSchedule(schedule_id, time));

  // Give some time for catalog version to be propagated.
  // Two times the HB frequency should be enough.
  SleepFor(MonoDelta::FromSeconds(2));

  // Read data using a new connection.
  auto new_conn = ASSERT_RESULT(PgConnect(client::kTableName.namespace_name()));

  LOG(INFO) << "Reading rows after restoration";
  ASSERT_TRUE(ASSERT_RESULT(VerifyData(&new_conn, prev_tablets_count)));
}

class YbAdminSnapshotScheduleTestWithYsqlAndManualSplitting
    : public YbAdminSnapshotScheduleAutoSplitting {
 public:
  std::vector<std::string> ExtraMasterFlags() override {
    return {
             "--snapshot_coordinator_cleanup_delay_ms=1000",
             "--snapshot_coordinator_poll_interval_ms=500",
             "--enable_automatic_tablet_splitting=false",
    };
  }
  std::vector<std::string> ExtraTSFlags() override {
    return { "--yb_num_shards_per_tserver=1",
             "--cleanup_split_tablets_interval_sec=1"
    };
  }

  void TestIOWithSnapshotScheduleAndSplit(bool test_write, bool perform_restore) {
    // Setup an RF1 so that we are only dealing with one tserver and its cache.
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_num_tablet_servers) = 1;
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_num_replicas) = 1;

    auto schedule_id = ASSERT_RESULT(PreparePg());

    auto conn = ASSERT_RESULT(PgConnect(client::kTableName.namespace_name()));

    ASSERT_OK(conn.ExecuteFormat(
        "CREATE TABLE $0 (key INT PRIMARY KEY, value TEXT) "
        "SPLIT INTO 1 tablets",
        client::kTableName.table_name()));

    // Note down time to restore.
    Timestamp time = ASSERT_RESULT(GetCurrentTime());

    // Insert enough data conducive to splitting.
    ASSERT_OK(InsertDataForSplitting(&conn));
    LOG(INFO) << "Inserted 5000 rows";

    // Read data so that partitions get updated.
    auto select_query = Format(
        "SELECT count(*) FROM $0", client::kTableName.table_name());
    auto rows = ASSERT_RESULT(conn.FetchRow<pgwrapper::PGUint64>(select_query));
    LOG(INFO) << "Before split found #rows " << rows;
    ASSERT_EQ(rows, 5000);

    // Trigger a manual split.
    ASSERT_OK(test_admin_client_->SplitTabletAndWait(
      client::kTableName.namespace_name(), client::kTableName.table_name(),
      /* wait_for_parent_deletion */ true));

    // Verify that cache gets refreshed post split.
    if (test_write) {
      auto insert_query = Format(
          "INSERT INTO $0 (key, value) VALUES (5001, 'after')", client::kTableName.table_name());
      ASSERT_OK(conn.Execute(insert_query));
    } else {
      select_query = Format(
          "SELECT count(*) FROM $0", client::kTableName.table_name());
      rows = ASSERT_RESULT(conn.FetchRow<pgwrapper::PGUint64>(select_query));
      LOG(INFO) << "After split found #rows " << rows;
      ASSERT_EQ(rows, 5000);
    }

    if (perform_restore) {
      ASSERT_OK(RestoreSnapshotSchedule(schedule_id, time));
      // TODO(Sanket): Remove this sleep and query the rpc
      // once GH#14601 is fixed.
      // Wait for 2 HBs for catalog version to be propagated.
      SleepFor(MonoDelta::FromSeconds(2));
      auto new_conn = ASSERT_RESULT(PgConnect(client::kTableName.namespace_name()));
      if (test_write) {
        auto insert_query = Format(
            "INSERT INTO $0 (key, value) VALUES (1, 'after')", client::kTableName.table_name());
        ASSERT_OK(new_conn.Execute(insert_query));
      } else {
        select_query = Format(
            "SELECT count(*) FROM $0", client::kTableName.table_name());
        rows = ASSERT_RESULT(new_conn.FetchRow<pgwrapper::PGUint64>(select_query));
        LOG(INFO) << "After restore found #rows " << rows;
        ASSERT_EQ(rows, 0);
      }
    }
  }
};

TEST_F_EX(YbAdminSnapshotScheduleTest, ReadsWithSnapshotScheduleAndSplit,
          YbAdminSnapshotScheduleTestWithYsqlAndManualSplitting) {
  TestIOWithSnapshotScheduleAndSplit(/* test_write = */ false, /* perform_restore = */ false);
}

TEST_F_EX(YbAdminSnapshotScheduleTest, WritesWithSnapshotScheduleAndSplit,
          YbAdminSnapshotScheduleTestWithYsqlAndManualSplitting) {
  TestIOWithSnapshotScheduleAndSplit(/* test_write = */ true, /* perform_restore = */ false);
}

TEST_F_EX(YbAdminSnapshotScheduleTest, WritesAfterRestoreWithSplit,
          YbAdminSnapshotScheduleTestWithYsqlAndManualSplitting) {
  TestIOWithSnapshotScheduleAndSplit(/* test_write = */ true, /* perform_restore = */ true);
}

TEST_F_EX(YbAdminSnapshotScheduleTest, ReadsAfterRestoreWithSplit,
          YbAdminSnapshotScheduleTestWithYsqlAndManualSplitting) {
  TestIOWithSnapshotScheduleAndSplit(/* test_write = */ false, /* perform_restore = */ true);
}

TEST_F_EX(YbAdminSnapshotScheduleTest, ReadsWithSnapshotScheduleAndSplitWithClusterRestart,
          YbAdminSnapshotScheduleTestWithYsqlAndManualSplitting) {
    // Setup an RF1 so that we are only dealing with one tserver and its cache.
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_num_tablet_servers) = 1;
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_num_replicas) = 1;
    auto schedule_id = ASSERT_RESULT(PreparePg());
    auto conn = ASSERT_RESULT(PgConnect(client::kTableName.namespace_name()));
    ASSERT_OK(conn.ExecuteFormat(
        "CREATE TABLE $0 (key INT PRIMARY KEY, value TEXT) "
        "SPLIT INTO 1 tablets",
        client::kTableName.table_name()));

    // Insert enough data conducive to splitting.
    ASSERT_OK(InsertDataForSplitting(&conn, 15000));
    LOG(INFO) << "Inserted 15000 rows";

    // Read data so that partitions get updated.
    auto select_query = Format(
        "SELECT count(*) FROM $0", client::kTableName.table_name());
    auto rows = ASSERT_RESULT(conn.FetchRow<pgwrapper::PGUint64>(select_query));
    LOG(INFO) << "Before split found #rows " << rows;
    ASSERT_EQ(rows, 15000);

    // Trigger a manual split.
    ASSERT_OK(test_admin_client_->SplitTabletAndWait(
      client::kTableName.namespace_name(), client::kTableName.table_name(),
      /* wait_for_parent_deletion */ true));

    LOG(INFO) << "Now restarting cluster";
    cluster_->Shutdown();
    ASSERT_OK(cluster_->Restart());
    LOG(INFO) << "Cluster restarted";

    conn = ASSERT_RESULT(PgConnect(client::kTableName.namespace_name()));
    auto t1 = ASSERT_RESULT(conn.FetchRow<pgwrapper::PGUint64>(
        Format("SELECT ((EXTRACT (EPOCH FROM CURRENT_TIMESTAMP))*1000000)::bigint")));
    LOG(INFO) << "Setting yb_read_time to " << t1;
    ASSERT_OK(conn.ExecuteFormat("SET yb_read_time TO $0", t1));
    rows = ASSERT_RESULT(conn.FetchRow<pgwrapper::PGUint64>(select_query));
    LOG(INFO) << "After split found #rows " << rows;
    ASSERT_EQ(rows, 15000);
}

TEST_F_EX(YbAdminSnapshotScheduleTest, ReadsWithMultipleSplitsPitrsAndDrop,
          YbAdminSnapshotScheduleTestWithYsqlAndManualSplitting) {
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_num_tablet_servers) = 1;
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_num_replicas) = 1;
    auto schedule_id = ASSERT_RESULT(PreparePg());
    auto conn = ASSERT_RESULT(PgConnect(client::kTableName.namespace_name()));
    ASSERT_OK(conn.ExecuteFormat(
        "CREATE TABLE $0 (key INT PRIMARY KEY, value TEXT) "
        "SPLIT INTO 1 tablets",
        client::kTableName.table_name()));

    Timestamp time_before_insert = ASSERT_RESULT(GetCurrentTime());

    // Insert enough data conducive to splitting.
    ASSERT_OK(InsertDataForSplitting(&conn));
    LOG(INFO) << "Inserted 5000 rows";

    Timestamp time = ASSERT_RESULT(GetCurrentTime());

    auto select_query = Format(
        "SELECT count(*) FROM $0", client::kTableName.table_name());
    auto rows = ASSERT_RESULT(conn.FetchRow<pgwrapper::PGUint64>(select_query));
    LOG(INFO) << "Before split found #rows " << rows;
    ASSERT_EQ(rows, 5000);

    // Trigger a manual split.
    ASSERT_OK(test_admin_client_->SplitTabletAndWait(
      client::kTableName.namespace_name(), client::kTableName.table_name(),
      /* wait_for_parent_deletion */ true));

    select_query = Format(
        "SELECT count(*) FROM $0", client::kTableName.table_name());
    rows = ASSERT_RESULT(conn.FetchRow<pgwrapper::PGUint64>(select_query));
    LOG(INFO) << "After split found #rows " << rows;
    ASSERT_EQ(rows, 5000);

    ASSERT_OK(RestoreSnapshotSchedule(schedule_id, time));
    SleepFor(MonoDelta::FromSeconds(2));
    auto new_conn = ASSERT_RESULT(PgConnect(client::kTableName.namespace_name()));
    select_query = Format(
        "SELECT count(*) FROM $0", client::kTableName.table_name());
    rows = ASSERT_RESULT(new_conn.FetchRow<pgwrapper::PGUint64>(select_query));
    LOG(INFO) << "After restore found #rows " << rows;
    ASSERT_EQ(rows, 5000);

    // Trigger another manual split.
    ASSERT_OK(test_admin_client_->SplitTabletAndWait(
        client::kTableName.namespace_name(), client::kTableName.table_name(),
        /* wait_for_parent_deletion */ true));

    {
      // Trigger another restore.
      ASSERT_OK(RestoreSnapshotSchedule(schedule_id, time_before_insert));
      SleepFor(MonoDelta::FromSeconds(2));
      auto new_conn = ASSERT_RESULT(PgConnect(client::kTableName.namespace_name()));
      select_query = Format(
          "SELECT count(*) FROM $0", client::kTableName.table_name());
      rows = ASSERT_RESULT(new_conn.FetchRow<pgwrapper::PGUint64>(select_query));
      LOG(INFO) << "After 2nd restore found #rows " << rows;
      ASSERT_EQ(rows, 0);
    }

    {
      auto new_conn = ASSERT_RESULT(PgConnect(client::kTableName.namespace_name()));
      auto drop_query = Format(
            "DROP TABLE $0", client::kTableName.table_name());
        ASSERT_OK(new_conn.Execute(drop_query));
        SleepFor(MonoDelta::FromSeconds(2));
    }

    // Perform another restore to a time after the drop.
    Timestamp time_after_drop = ASSERT_RESULT(GetCurrentTime());
    ASSERT_OK(RestoreSnapshotSchedule(schedule_id, time_after_drop));
  }


TEST_F(YbAdminSnapshotScheduleTest, RestoreToBeforePreviousRestoreAt) {
  const auto retention = kInterval * 5 * kTimeMultiplier;
  auto schedule_id = ASSERT_RESULT(PrepareCql(kInterval, retention));
  auto conn = ASSERT_RESULT(CqlConnect(client::kTableName.namespace_name()));

  std::this_thread::sleep_for(FLAGS_max_clock_skew_usec * 1us);
  Timestamp time1(ASSERT_RESULT(WallClock()->Now()).time_point);
  LOG(INFO) << "Time1: " << time1;

  ASSERT_OK(conn.ExecuteQueryFormat(
      "CREATE TABLE $0 (key INT PRIMARY KEY, value TEXT) WITH tablets = 1",
      client::kTableName.table_name()));

  auto insert_pattern = Format(
      "INSERT INTO $0 (key, value) VALUES (1, '$$0')", client::kTableName.table_name());
  ASSERT_OK(conn.ExecuteQueryFormat(insert_pattern, "before"));

  auto select_expr = Format("SELECT * FROM $0", client::kTableName.table_name());
  auto rows = ASSERT_RESULT(conn.ExecuteAndRenderToString(select_expr));
  ASSERT_EQ(rows, "1,before");

  ASSERT_OK(RestoreSnapshotSchedule(schedule_id, time1));
  std::this_thread::sleep_for(3s * kTimeMultiplier);

  auto s = conn.ExecuteAndRenderToString(select_expr);
  ASSERT_NOK(s);
  ASSERT_STR_CONTAINS(s.status().message().ToBuffer(), "Object Not Found");

  ASSERT_OK(conn.ExecuteQueryFormat(
      "CREATE TABLE $0 (key INT PRIMARY KEY, value TEXT) WITH tablets = 1",
      client::kTableName.table_name()));
  ASSERT_OK(conn.ExecuteQueryFormat(insert_pattern, "new"));

  // Restore to time0 which is 1 us before time1.
  Timestamp time0(time1.value() - 1);
  LOG(INFO) << "Time0: " << time0;
  ASSERT_OK(RestoreSnapshotSchedule(schedule_id, time0));
  std::this_thread::sleep_for(3s * kTimeMultiplier);
  ASSERT_OK(WaitTabletsCleaned(CoarseMonoClock::now() + retention + kInterval));
}

TEST_F(YbAdminSnapshotScheduleTest, RestoreToAfterPreviousCompleteAt) {
  const auto retention = kInterval * 5 * kTimeMultiplier;
  auto schedule_id = ASSERT_RESULT(PrepareCql(kInterval, retention));
  auto conn = ASSERT_RESULT(CqlConnect(client::kTableName.namespace_name()));

  std::this_thread::sleep_for(FLAGS_max_clock_skew_usec * 1us);
  Timestamp time1(ASSERT_RESULT(WallClock()->Now()).time_point);
  LOG(INFO) << "Time1: " << time1;

  ASSERT_OK(conn.ExecuteQueryFormat(
      "CREATE TABLE $0 (key INT PRIMARY KEY, value TEXT) WITH tablets = 1",
      client::kTableName.table_name()));

  auto insert_pattern = Format(
      "INSERT INTO $0 (key, value) VALUES (1, '$$0')", client::kTableName.table_name());
  ASSERT_OK(conn.ExecuteQueryFormat(insert_pattern, "before"));

  auto select_expr = Format("SELECT * FROM $0", client::kTableName.table_name());
  auto rows = ASSERT_RESULT(conn.ExecuteAndRenderToString(select_expr));
  ASSERT_EQ(rows, "1,before");

  ASSERT_OK(RestoreSnapshotSchedule(schedule_id, time1));
  std::this_thread::sleep_for(3s * kTimeMultiplier);

  auto s = conn.ExecuteAndRenderToString(select_expr);
  ASSERT_NOK(s);
  ASSERT_STR_CONTAINS(s.status().message().ToBuffer(), "Object Not Found");

  ASSERT_OK(conn.ExecuteQueryFormat(
      "CREATE TABLE $0 (key INT PRIMARY KEY, value TEXT) WITH tablets = 1",
      client::kTableName.table_name()));

  Timestamp time2(ASSERT_RESULT(WallClock()->Now()).time_point);
  LOG(INFO) << "Time2: " << time2;

  ASSERT_OK(conn.ExecuteQueryFormat(insert_pattern, "new"));

  rows = ASSERT_RESULT(conn.ExecuteAndRenderToString(select_expr));
  ASSERT_EQ(rows, "1,new");

  ASSERT_OK(RestoreSnapshotSchedule(schedule_id, time2));
  std::this_thread::sleep_for(3s * kTimeMultiplier);

  rows = ASSERT_RESULT(conn.ExecuteAndRenderToString(select_expr));
  ASSERT_EQ(rows, "");
}

TEST_F(YbAdminSnapshotScheduleTest, DisallowForwardRestore) {
  const auto retention = kInterval * 5 * kTimeMultiplier;
  auto schedule_id = ASSERT_RESULT(PrepareCql(kInterval, retention));
  auto conn = ASSERT_RESULT(CqlConnect(client::kTableName.namespace_name()));

  std::this_thread::sleep_for(FLAGS_max_clock_skew_usec * 1us);
  Timestamp time1(ASSERT_RESULT(WallClock()->Now()).time_point);
  LOG(INFO) << "Time1: " << time1;

  ASSERT_OK(conn.ExecuteQueryFormat(
      "CREATE TABLE $0 (key INT PRIMARY KEY, value TEXT) WITH tablets = 1",
      client::kTableName.table_name()));

  auto insert_pattern = Format(
      "INSERT INTO $0 (key, value) VALUES (1, '$$0')", client::kTableName.table_name());
  ASSERT_OK(conn.ExecuteQueryFormat(insert_pattern, "before"));

  Timestamp time2(ASSERT_RESULT(WallClock()->Now()).time_point);
  LOG(INFO) << "Time2: " << time2;

  ASSERT_OK(conn.ExecuteQueryFormat(insert_pattern, "after"));

  auto select_expr = Format("SELECT * FROM $0", client::kTableName.table_name());
  auto rows = ASSERT_RESULT(conn.ExecuteAndRenderToString(select_expr));
  ASSERT_EQ(rows, "1,after");

  LOG(INFO) << "Start restoring to Time1";
  ASSERT_OK(RestoreSnapshotSchedule(schedule_id, time1));
  std::this_thread::sleep_for(3s * kTimeMultiplier);

  auto s = conn.ExecuteAndRenderToString(select_expr);
  ASSERT_NOK(s);
  ASSERT_STR_CONTAINS(s.status().message().ToBuffer(), "Object Not Found");

  Status s2 = RestoreSnapshotSchedule(schedule_id, time2);
  ASSERT_NOK(s2);
  ASSERT_STR_CONTAINS(
      s2.message().ToBuffer(), "Cannot perform a forward restore.");
}

TEST_F(YbAdminSnapshotScheduleTest, CatalogLoadRace) {
  auto schedule_id = ASSERT_RESULT(PrepareCql());

  auto conn = ASSERT_RESULT(CqlConnect(client::kTableName.namespace_name()));

  // Change the snapshot throttling flags.
  ASSERT_OK(cluster_->SetFlagOnMasters("max_concurrent_snapshot_rpcs", "-1"));
  ASSERT_OK(cluster_->SetFlagOnMasters("max_concurrent_snapshot_rpcs_per_tserver", "1"));
  ASSERT_OK(cluster_->SetFlagOnMasters("schedule_snapshot_rpcs_out_of_band", "true"));
  // Delay loading of cluster config by 2 secs (i.e. 4 cycles of snapshot coordinator).
  // This ensures that the snapshot coordinator accesses an empty cluster config at least once
  // and thus triggers the codepath where the case is handled
  // and a default value is used for throttling.
  ASSERT_OK(cluster_->SetFlagOnMasters("TEST_slow_cluster_config_load_secs", "2"));

  Timestamp time(ASSERT_RESULT(WallClock()->Now()).time_point);
  // Restore to trigger loading cluster config.
  ASSERT_OK(RestoreSnapshotSchedule(schedule_id, time));
}

class YbAdminSnapshotScheduleFlushTest : public YbAdminSnapshotScheduleTest {
 public:
  std::vector<std::string> ExtraMasterFlags() override {
    // To speed up tests.
    return { "--snapshot_coordinator_cleanup_delay_ms=1000",
             "--snapshot_coordinator_poll_interval_ms=500",
             "--enable_automatic_tablet_splitting=true",
             "--enable_transactional_ddl_gc=false",
             "--flush_rocksdb_on_shutdown=false" };
  }
};

TEST_F_EX(YbAdminSnapshotScheduleTest, TestSnapshotBootstrap, YbAdminSnapshotScheduleFlushTest) {
  LOG(INFO) << "Create cluster";
  CreateCluster(kClusterName, ExtraTSFlags(), ExtraMasterFlags());

  // Disable modifying flushed frontier when snapshot is created.
  ASSERT_OK(cluster_->SetFlagOnMasters("TEST_modify_flushed_frontier_snapshot_op", "false"));

  {
    // Create a database and a table.
    auto conn = ASSERT_RESULT(CqlConnect());
    ASSERT_OK(conn.ExecuteQuery(
        Format("CREATE KEYSPACE IF NOT EXISTS $0", client::kTableName.namespace_name())));

    conn = ASSERT_RESULT(CqlConnect(client::kTableName.namespace_name()));

    ASSERT_OK(conn.ExecuteQueryFormat(
        "CREATE TABLE $0 (key INT PRIMARY KEY, value TEXT) WITH tablets = 1",
        client::kTableName.table_name()));
    LOG(INFO) << "Created Keyspace and table";

    // Create a CREATE_ON_MASTER op in WALs without flushing frontier.
    ASSERT_OK(CallAdmin(
        "create_keyspace_snapshot", Format("ycql.$0", client::kTableName.namespace_name())));
    SleepFor(MonoDelta::FromSeconds(5 * kTimeMultiplier));
    LOG(INFO) << "Created snapshot on keyspace";

    // Enable modifying flushed frontier when snapshot is replayed.
    LOG(INFO) << "Resetting test flag to modify flushed frontier";
  }

  // Restart the masters so that this op gets replayed.
  ASSERT_OK(cluster_->SetFlagOnMasters("TEST_modify_flushed_frontier_snapshot_op", "true"));
  LOG(INFO) << "Restart#1";
  cluster_->Shutdown();
  ASSERT_OK(cluster_->Restart());

  // Restart the masters again. Now this op shouldn't be replayed.
  LOG(INFO) << "Restart#2";
  cluster_->Shutdown();
  ASSERT_OK(cluster_->Restart());
}

class YbAdminSnapshotScheduleFailoverTests : public YbAdminSnapshotScheduleTest {
 public:
  std::vector<std::string> ExtraMasterFlags() override {
    // Slow down restoration rpcs.
    return { "--snapshot_coordinator_cleanup_delay_ms=1000",
             "--snapshot_coordinator_poll_interval_ms=5000",
             "--enable_automatic_tablet_splitting=true",
             "--max_concurrent_restoration_rpcs=1",
             "--schedule_restoration_rpcs_out_of_band=false",
             "--TEST_fatal_on_snapshot_verify=false",
             Format("--TEST_play_pending_uncommitted_entries=$0",
                    replay_uncommitted_ ? "true" : "false")};
  }

  Status ClusterRestartTest(bool replay_uncommitted);

  void SetReplayUncommitted(bool replay_uncommitted) {
    replay_uncommitted_ = replay_uncommitted;
  }

 private:
  bool replay_uncommitted_ = false;
};

Status YbAdminSnapshotScheduleFailoverTests::ClusterRestartTest(bool replay_uncommitted) {
  SetReplayUncommitted(replay_uncommitted);
  auto schedule_id = VERIFY_RESULT(PrepareCql());
  LOG(INFO) << "Snapshot schedule id " << schedule_id;

  std::string restoration_id;
  {
    // Don't keep the CassandraSession open during the restart. Doing so exposes a data race inside
    // the cassandra-cpp-driver library.
    auto conn = VERIFY_RESULT(CqlConnect(client::kTableName.namespace_name()));

    // Create a table with large number of tablets.
    RETURN_NOT_OK(conn.ExecuteQueryFormat(
        "CREATE TABLE $0 (key INT PRIMARY KEY, value TEXT) WITH TABLETS = 24",
        client::kTableName.table_name()));

    // Insert some data.
    RETURN_NOT_OK(conn.ExecuteQueryFormat(
        "INSERT INTO $0 (key, value) values (1, 'before')", client::kTableName.table_name()));

    LOG(INFO) << "Created Keyspace and table";

    // Record time for restoring.
    Timestamp time(VERIFY_RESULT(WallClock()->Now()).time_point);

    // Drop the table.
    RETURN_NOT_OK(conn.ExecuteQueryFormat("DROP TABLE $0", client::kTableName.table_name()));
    LOG(INFO) << "Dropped the table";

    // Now start restore to the noted time. Since the RPCs are slow, we can restart
    // the cluster in the meantime.
    RETURN_NOT_OK(
        cluster_->SetFlagOnMasters("TEST_delay_sys_catalog_restore_on_followers_secs", "2"));
    restoration_id = VERIFY_RESULT(StartRestoreSnapshotSchedule(schedule_id, time));

    // Wait for a second to flush.
    SleepFor(MonoDelta::FromSeconds(1));
  }

  LOG(INFO) << "Now restarting cluster";
  cluster_->Shutdown();
  RETURN_NOT_OK(cluster_->Restart());
  LOG(INFO) << "Cluster restarted";

  // Now speed up rpcs.
  RETURN_NOT_OK(cluster_->SetFlagOnMasters("schedule_restoration_rpcs_out_of_band", "true"));
  RETURN_NOT_OK(cluster_->SetFlagOnMasters("max_concurrent_restoration_rpcs", "9"));
  RETURN_NOT_OK(cluster_->SetFlagOnMasters("snapshot_coordinator_poll_interval_ms", "500"));

  RETURN_NOT_OK(WaitRestorationDone(restoration_id, 120s * kTimeMultiplier));

  // Validate data.
  auto conn = VERIFY_RESULT(CqlConnect(client::kTableName.namespace_name()));
  auto select_expr = Format("SELECT * FROM $0", client::kTableName.table_name());
  auto rows = VERIFY_RESULT(conn.ExecuteAndRenderToString(select_expr));
  LOG(INFO) << "Data after restoration: " << rows;
  if (rows != "1,before") {
    return STATUS_FORMAT(IllegalState, "Expected 1,before, found $0", rows);
  }
  return Status::OK();
}

TEST_F(YbAdminSnapshotScheduleFailoverTests, LeaderFailoverDuringRestorationRpcs) {
  auto schedule_id = ASSERT_RESULT(PrepareCql());
  LOG(INFO) << "Snapshot schedule id " << schedule_id;

  auto conn = ASSERT_RESULT(CqlConnect(client::kTableName.namespace_name()));

  // Create a table with large number of tablets.
  ASSERT_OK(conn.ExecuteQueryFormat(
      "CREATE TABLE $0 (key INT PRIMARY KEY, value TEXT) WITH TABLETS = 24",
      client::kTableName.table_name()));

  // Insert some data.
  ASSERT_OK(conn.ExecuteQueryFormat(
      "INSERT INTO $0 (key, value) values (1, 'before')",
      client::kTableName.table_name()));

  LOG(INFO) << "Created Keyspace and table";

  // Record time for restoring.
  Timestamp time(ASSERT_RESULT(WallClock()->Now()).time_point);

  // Drop the table.
  ASSERT_OK(conn.ExecuteQueryFormat(
      "DROP TABLE $0", client::kTableName.table_name()));
  LOG(INFO) << "Dropped the table";

  // Now start restore to the noted time. Since the RPCs are slow, we can failover the master
  // leader when they are in progress to see if restoration still completes.
  auto restoration_id = ASSERT_RESULT(StartRestoreSnapshotSchedule(schedule_id, time));

  ASSERT_OK(cluster_->StepDownMasterLeaderAndWaitForNewLeader());
  LOG(INFO) << "Master leader changed";

  // Now speed up rpcs.
  ASSERT_OK(cluster_->SetFlagOnMasters("schedule_restoration_rpcs_out_of_band", "true"));
  ASSERT_OK(cluster_->SetFlagOnMasters("max_concurrent_restoration_rpcs", "9"));
  ASSERT_OK(cluster_->SetFlagOnMasters("snapshot_coordinator_poll_interval_ms", "500"));

  ASSERT_OK(WaitRestorationDone(restoration_id, 120s * kTimeMultiplier));

  // Validate data.
  auto select_expr = Format("SELECT * FROM $0", client::kTableName.table_name());
  auto rows = ASSERT_RESULT(conn.ExecuteAndRenderToString(select_expr));
  LOG(INFO) << "Data after restoration: " << rows;
  ASSERT_EQ(rows, "1,before");
}

TEST_F(YbAdminSnapshotScheduleFailoverTests, ClusterRestartDuringRestore) {
  ASSERT_OK(ClusterRestartTest(false));
}

TEST_F(YbAdminSnapshotScheduleFailoverTests, ClusterRestartDuringRestoreWithReplayUncommitted) {
  ASSERT_OK(ClusterRestartTest(true));
}

TEST_F(YbAdminSnapshotScheduleFailoverTests, LeaderFailoverDuringSysCatalogRestorationPhase) {
  auto schedule_id = ASSERT_RESULT(PrepareCql());
  LOG(INFO) << "Snapshot schedule id " << schedule_id;

  auto conn = ASSERT_RESULT(CqlConnect(client::kTableName.namespace_name()));

  // Create table with large number of tablets.
  ASSERT_OK(conn.ExecuteQueryFormat(
      "CREATE TABLE $0 (key INT PRIMARY KEY, value TEXT) WITH TABLETS = 24",
      client::kTableName.table_name()));

  // Insert some data.
  ASSERT_OK(conn.ExecuteQueryFormat(
      "INSERT INTO $0 (key, value) values (1, 'before')",
      client::kTableName.table_name()));

  LOG(INFO) << "Created Keyspace and table";

  // Set the crash flag only on the leader master.
  auto* leader = cluster_->GetLeaderMaster();
  ASSERT_OK(cluster_->SetFlag(leader, "TEST_crash_during_sys_catalog_restoration", "1.0"));
  LOG(INFO) << "Crash flag set on the leader master";

  // Record time for restoring.
  Timestamp time(ASSERT_RESULT(WallClock()->Now()).time_point);

  // Drop the table.
  ASSERT_OK(conn.ExecuteQueryFormat(
      "DROP TABLE $0", client::kTableName.table_name()));
  LOG(INFO) << "Table dropped";

  // Now start restore to the noted time. Because of the test flag, the master leader
  // will crash during the sys catalog restoration phase. We can then validate if
  // restoration still succeeds.
  auto restoration_id_result = StartRestoreSnapshotSchedule(schedule_id, time);
  ASSERT_NOK(restoration_id_result);

  // Since we don't have the restoration id, query the new master leader for it.
  auto restoration_ids = ASSERT_RESULT(GetAllRestorationIds());
  ASSERT_EQ(restoration_ids.size(), 1);
  LOG(INFO) << "Restoration id " << restoration_ids[0];

  // Now speed up rpcs.
  auto* new_leader = cluster_->GetLeaderMaster();
  ASSERT_OK(cluster_->SetFlag(new_leader, "schedule_restoration_rpcs_out_of_band", "true"));
  ASSERT_OK(cluster_->SetFlag(new_leader, "max_concurrent_restoration_rpcs", "9"));
  ASSERT_OK(cluster_->SetFlag(new_leader, "snapshot_coordinator_poll_interval_ms", "500"));

  ASSERT_OK(WaitRestorationDone(restoration_ids[0], 120s * kTimeMultiplier));

  // Validate data.
  auto select_expr = Format("SELECT * FROM $0", client::kTableName.table_name());
  auto rows = ASSERT_RESULT(conn.ExecuteAndRenderToString(select_expr));
  LOG(INFO) << "Rows: " << rows;
  ASSERT_EQ(rows, "1,before");

  // Restart all masters just so that the test doesn't fail during teardown().
  ASSERT_OK(RestartAllMasters(cluster_.get()));
}

TEST_F(YbAdminSnapshotScheduleFailoverTests, LeaderFailoverRestoreSnapshot) {
  LOG(INFO) << "Create cluster";
  CreateCluster(kClusterName, ExtraTSFlags(), ExtraMasterFlags());

  // Create a database and a table.
  auto conn = ASSERT_RESULT(CqlConnect());
  ASSERT_OK(conn.ExecuteQuery(Format(
      "CREATE KEYSPACE IF NOT EXISTS $0", client::kTableName.namespace_name())));

  conn = ASSERT_RESULT(CqlConnect(client::kTableName.namespace_name()));

  // Create table with large number of tablets.
  ASSERT_OK(conn.ExecuteQueryFormat(
      "CREATE TABLE $0 (key INT PRIMARY KEY, value TEXT) WITH tablets = 24",
      client::kTableName.table_name()));

  // Insert some data.
  ASSERT_OK(conn.ExecuteQueryFormat(
      "INSERT INTO $0 (key, value) values (1, 'before')",
      client::kTableName.table_name()));
  LOG(INFO) << "Created Keyspace and table";

  // Create a snapshot.
  auto out = ASSERT_RESULT(
      CallAdmin("create_keyspace_snapshot",
                Format("ycql.$0", client::kTableName.namespace_name())));

  const std::vector<std::string> admin_result = strings::Split(out, ": ");
  const auto snapshot_id = admin_result[1].substr(0, admin_result[1].size() - 1);
  LOG(INFO) << "Snapshot id " << snapshot_id;

  // Wait for snapshot to be created.
  ASSERT_OK(WaitFor([this]() -> Result<bool> {
    std::string out = VERIFY_RESULT(CallAdmin("list_snapshots"));
    LOG(INFO) << out;
    return out.find("COMPLETE") != std::string::npos;
  }, 120s, "Wait for snapshot to be created"));

  // Update the entry.
  ASSERT_OK(conn.ExecuteQueryFormat(
      "UPDATE $0 SET value='after' where key=1",
      client::kTableName.table_name()));
  auto select_expr = Format("SELECT * FROM $0", client::kTableName.table_name());
  auto rows = ASSERT_RESULT(conn.ExecuteAndRenderToString(select_expr));
  LOG(INFO) << "Rows after update: " << rows;
  ASSERT_EQ(rows, "1,after");

  // Restore this snapshot now.
  out = ASSERT_RESULT(CallAdmin("restore_snapshot", snapshot_id));

  // Failover the leader.
  ASSERT_OK(cluster_->StepDownMasterLeaderAndWaitForNewLeader());
  LOG(INFO) << "Failed over the master leader";

  // Now speed up rpcs.
  ASSERT_OK(cluster_->SetFlagOnMasters("schedule_restoration_rpcs_out_of_band", "true"));
  ASSERT_OK(cluster_->SetFlagOnMasters("max_concurrent_restoration_rpcs", "9"));
  ASSERT_OK(cluster_->SetFlagOnMasters("snapshot_coordinator_poll_interval_ms", "500"));

  // Wait for restoration to finish.
  ASSERT_OK(WaitFor([this]() -> Result<bool> {
    std::string out = VERIFY_RESULT(CallAdmin("list_snapshots"));
    LOG(INFO) << out;
    return out.find("RESTORED") != std::string::npos;
  }, 120s, "Wait for restoration to complete"));

  // Validate data.
  select_expr = Format("SELECT * FROM $0", client::kTableName.table_name());
  rows = ASSERT_RESULT(conn.ExecuteAndRenderToString(select_expr));
  LOG(INFO) << "Rows after restoration: " << rows;
  ASSERT_EQ(rows, "1,before");
}

// Tests that if the master leader crashes while dropping a table (after marking the table as
// HIDING), the table is marked as HIDDEN when the new leader reloads the sys.catalog. i.e ensure
// that the table is never stuck in HIDING state.
TEST_F(YbAdminSnapshotScheduleTest, DroppedTableMarkedHiddenAfterFailover) {
  auto schedule_id = ASSERT_RESULT(PrepareQl(kRetention, kRetention + 1s));
  LOG(INFO) << "Create table";
  ASSERT_NO_FATALS(
      client::kv_table_test::CreateTable(client::Transactional::kTrue, 3, client_.get(), &table_));
  ASSERT_OK(cluster_->SetFlagOnMasters("TEST_simulate_crash_after_table_marked_deleting", "true"));
  LOG(INFO) << "Delete table";
  ASSERT_NOK(client_->DeleteTable(client::kTableName));
  LOG(INFO) << "Stepping down the master leader";
  ASSERT_OK(cluster_->StepDownMasterLeaderAndWaitForNewLeader());
  MonoDelta timeout = 30s;
  // Wait until the table is marked as hidden.
  ASSERT_OK(Wait(
      [&]() -> Result<bool> {
        auto proxy = cluster_->GetLeaderMasterProxy<master::MasterDdlProxy>();
        master::ListTablesRequestPB req;
        master::ListTablesResponsePB resp;
        rpc::RpcController controller;
        controller.set_timeout(timeout);
        req.set_include_not_running(true);
        RETURN_NOT_OK(proxy.ListTables(req, &resp, &controller));
        RETURN_NOT_OK(ResponseStatus(resp));
        for (const auto& table : resp.tables()) {
          if (table.table_type() != TableType::TRANSACTION_STATUS_TABLE_TYPE &&
              table.relation_type() != master::RelationType::SYSTEM_TABLE_RELATION &&
              !table.hidden()) {
            LOG(INFO) << "Not yet hidden table: " << table.ShortDebugString();
            return false;
          }
        }
        LOG(INFO) << "All Tables are Hidden";
        return true;
      },
      CoarseMonoClock::now() + timeout, "Are Tables Hidden"));
}

class YbAdminSnapshotScheduleTestWithLB : public YbAdminSnapshotScheduleTest {
  std::vector<std::string> ExtraMasterFlags() override {
    std::vector<std::string> flags;
    flags = YbAdminSnapshotScheduleTest::ExtraMasterFlags();
    flags.push_back("--enable_load_balancing=true");

    return flags;
  }

 public:
  void WaitForLoadBalanceCompletion(yb::MonoDelta timeout) {
    ASSERT_OK(WaitFor([&]() -> Result<bool> {
      bool is_idle = VERIFY_RESULT(client_->IsLoadBalancerIdle());
      return !is_idle;
    }, timeout, "IsLoadBalancerActive"));

    ASSERT_OK(WaitFor([&]() -> Result<bool> {
      return client_->IsLoadBalancerIdle();
    }, timeout, "IsLoadBalancerIdle"));
  }

  Result<std::vector<uint32_t>> GetTServerLoads(yb::MonoDelta timeout) {
    std::vector<uint32_t> tserver_loads;
    for (size_t i = 0; i != cluster_->num_tablet_servers(); ++i) {
      auto proxy = cluster_->GetTServerProxy<tserver::TabletServerServiceProxy>(i);
      tserver::ListTabletsRequestPB req;
      tserver::ListTabletsResponsePB resp;
      rpc::RpcController controller;
      controller.set_timeout(timeout);
      RETURN_NOT_OK(proxy.ListTablets(req, &resp, &controller));
      int tablet_count = 0;
      for (const auto& tablet : resp.status_and_schema()) {
        if (tablet.tablet_status().table_type() == TableType::TRANSACTION_STATUS_TABLE_TYPE) {
          continue;
        }
        if (tablet.tablet_status().namespace_name() == client::kTableName.namespace_name()) {
          if (tablet.tablet_status().tablet_data_state() != tablet::TABLET_DATA_TOMBSTONED) {
            ++tablet_count;
          }
        }
      }
      LOG(INFO) << "For TS " << cluster_->tablet_server(i)->id() << ", load: " << tablet_count;
      tserver_loads.push_back(tablet_count);
    }
    return tserver_loads;
  }

  void WaitForLoadToBeBalanced(yb::MonoDelta timeout) {
    ASSERT_OK(WaitFor([&]() -> Result<bool> {
      auto tserver_loads = VERIFY_RESULT(GetTServerLoads(timeout));
      return integration_tests::AreLoadsBalanced(tserver_loads);
    }, timeout, "Are loads balanced"));
  }
};

TEST_F(YbAdminSnapshotScheduleTestWithLB, TestLBHiddenTables) {
  // Create a schedule.
  auto schedule_id = ASSERT_RESULT(PrepareCql());

  // Create a table with 8 tablets.
  LOG(INFO) << "Create table " << client::kTableName.table_name() << " with 8 tablets";
  ASSERT_NO_FATALS(client::kv_table_test::CreateTable(
      client::Transactional::kTrue, 8, client_.get(), &table_));

  // Drop the table so that it becomes Hidden.
  LOG(INFO) << "Hiding table " << client::kTableName.table_name();
  ASSERT_OK(client_->DeleteTable(client::kTableName));

  // Add a tserver and wait for LB to balance the load.
  LOG(INFO) << "Adding a fourth tablet server";
  std::vector<std::string> ts_flags = ExtraTSFlags();
  ASSERT_OK(cluster_->AddTabletServer(true, ts_flags));
  ASSERT_OK(cluster_->WaitForTabletServerCount(4, 30s));

  // Wait for LB to be idle.
  WaitForLoadBalanceCompletion(30s * kTimeMultiplier * 10);

  // Validate loads are balanced.
  WaitForLoadToBeBalanced(30s * kTimeMultiplier * 10);
}

class YbAdminSnapshotScheduleTestWithLBYsql : public YbAdminSnapshotScheduleTestWithLB {
 public:
  void UpdateMiniClusterOptions(ExternalMiniClusterOptions* opts) override {
    opts->enable_ysql = true;
    opts->extra_tserver_flags.emplace_back("--ysql_num_shards_per_tserver=1");
    opts->num_masters = 3;
    opts->extra_master_flags.emplace_back("--enable_ysql_tablespaces_for_placement=true");
  }

  // Adds tserver in c1.r1 and specified zone.
  Status AddTServerInZone(const std::string& zone, int count) {
    std::vector<std::string> ts_flags = ExtraTSFlags();
    ts_flags.push_back("--placement_cloud=c1");
    ts_flags.push_back("--placement_region=r1");
    ts_flags.push_back(Format("--placement_zone=$0", zone));
    RETURN_NOT_OK(cluster_->AddTabletServer(true, ts_flags));
    RETURN_NOT_OK(cluster_->WaitForTabletServerCount(count, 30s));
    return Status::OK();
  }

  std::string GetCreateTablespaceCommand() {
    return "create tablespace demo_ts with (replica_placement='{\"num_replicas\": 3, "
           "\"placement_blocks\": [{\"cloud\":\"c1\", \"region\":\"r1\", "
           "\"zone\":\"z1\", \"min_num_replicas\":1}, "
           "{\"cloud\":\"c1\", \"region\":\"r1\", \"zone\":\"z2\", "
           "\"min_num_replicas\":1}, {\"cloud\":\"c1\", \"region\":\"r1\", "
           "\"zone\":\"z3\", \"min_num_replicas\":1}]}')";
  }
};

TEST_F_EX(YbAdminSnapshotScheduleTest, PgsqlPreventTablespaceDrop,
          YbAdminSnapshotScheduleTestWithLBYsql) {
  // Start a cluster with 3 nodes. Create a snapshot schedule on a db.
  auto schedule_id = ASSERT_RESULT(PreparePg());
  LOG(INFO) << "Cluster started with 3 nodes";

  // Add 3 more tablet servers in custom placments.
  ASSERT_OK(AddTServerInZone("z1", 4));
  ASSERT_OK(AddTServerInZone("z2", 5));
  ASSERT_OK(AddTServerInZone("z3", 6));
  LOG(INFO) << "Added 3 more tservers in z1, z2 and z3";

  auto conn = ASSERT_RESULT(PgConnect(client::kTableName.namespace_name()));

  // Create a tablespace and an associated table.
  std::string tblspace_command = GetCreateTablespaceCommand();

  LOG(INFO) << "Tablespace command: " << tblspace_command;
  ASSERT_OK(conn.Execute(tblspace_command));

  ASSERT_OK(conn.Execute(
      "CREATE TABLE test_table (key INT PRIMARY KEY, value TEXT) TABLESPACE demo_ts"));
  ASSERT_OK(conn.Execute("INSERT INTO test_table VALUES (1, 'before')"));
  LOG(INFO) << "Created tablespace and table";

  // Now drop the table.
  ASSERT_OK(conn.Execute("DROP TABLE test_table"));
  LOG(INFO) << "Dropped the table test_table";

  // Try dropping the tablespace, it should fail.
  auto res = conn.Execute("DROP TABLESPACE demo_ts");
  LOG(INFO) << res.ToString();
  ASSERT_FALSE(res.ok());
  ASSERT_STR_CONTAINS(
      res.ToString(), "Dropping tablespaces is not allowed on clusters "
                      "with Point in Time Restore activated");

  // Delete the schedule.
  ASSERT_OK(DeleteSnapshotSchedule(schedule_id));
  LOG(INFO) << "Deleted snapshot schedule successfully";

  // Now drop the tablespace, it should succeed.
  ASSERT_OK(conn.Execute("DROP TABLESPACE demo_ts"));
  LOG(INFO) << "Successfully dropped the tablespace";
}

TEST_F_EX(
    YbAdminSnapshotScheduleTest, PgsqlRestoreDroppedTableWithTablespace,
    YbAdminSnapshotScheduleTestWithLBYsql) {
  // Start a cluster with 3 nodes. Create a snapshot schedule on a db.
  auto schedule_id = ASSERT_RESULT(PreparePg());
  LOG(INFO) << "Cluster started with 3 nodes";

  // Add 3 more tablet servers in custom placments.
  ASSERT_OK(AddTServerInZone("z1", 4));
  ASSERT_OK(AddTServerInZone("z2", 5));
  ASSERT_OK(AddTServerInZone("z3", 6));
  LOG(INFO) << "Added 3 more tservers in z1, z2 and z3";

  auto conn = ASSERT_RESULT(PgConnect(client::kTableName.namespace_name()));

  // Create a tablespace and an associated table.
  std::string tblspace_command = GetCreateTablespaceCommand();

  LOG(INFO) << "Tablespace command: " << tblspace_command;
  ASSERT_OK(conn.Execute(tblspace_command));

  ASSERT_OK(conn.Execute(
      "CREATE TABLE test_table (key INT PRIMARY KEY, value TEXT) "
      "TABLESPACE demo_ts SPLIT INTO 24 TABLETS"));
  ASSERT_OK(conn.Execute("INSERT INTO test_table VALUES (1, 'before')"));
  LOG(INFO) << "Created tablespace and table with 24 tablets";

  // Wait for some time before noting down the time.
  SleepFor(MonoDelta::FromSeconds(5 * kTimeMultiplier));

  // Note down the time.
  Timestamp time(ASSERT_RESULT(WallClock()->Now()).time_point);

  // Now drop the table.
  ASSERT_OK(conn.Execute("DROP TABLE test_table"));
  LOG(INFO) << "Dropped the table test_table";

  // Restore to the time when the table existed.
  ASSERT_OK(RestoreSnapshotSchedule(schedule_id, time));

  // Verify data.
  auto res = ASSERT_RESULT(conn.FetchRow<std::string>("SELECT value FROM test_table"));
  LOG(INFO) << "Got value " << res;
  ASSERT_EQ(res, "before");

  // Add another tserver in z1, the load should get evenly balanced.
  ASSERT_OK(AddTServerInZone("z1", 7));
  LOG(INFO) << "Added tserver 7";

  // Validate loads are balanced.
  ASSERT_OK(WaitFor([&]() -> Result<bool> {
    auto tserver_loads = VERIFY_RESULT(GetTServerLoads(30s * kTimeMultiplier * 10));
    for (size_t i = 0; i < cluster_->num_tablet_servers(); i++) {
      if (i < 3 && tserver_loads[i] != 0) {
        return false;
      }
      if ((i == 3 || i == 6) && tserver_loads[i] != 12) {
        return false;
      }
      if ((i == 4 || i == 5) && tserver_loads[i] != 24) {
        return false;
      }
    }
    return true;
  }, 30s * kTimeMultiplier * 10, "Are loads balanced"));
  LOG(INFO) << "Loads are now balanced";

  // Verify table is still functional.
  ASSERT_OK(conn.Execute("INSERT INTO test_table (key, value) VALUES (2, 'after')"));
  res = ASSERT_RESULT(conn.FetchRow<std::string>("SELECT value FROM test_table WHERE key=2"));
  LOG(INFO) << "Got value " << res;
  ASSERT_EQ(res, "after");
}

TEST_F_EX(YbAdminSnapshotScheduleTest, CreateDuplicateSchedules,
          YbAdminSnapshotScheduleTestWithYsql) {
  ASSERT_OK(PrepareCommon());

  auto conn = ASSERT_RESULT(PgConnect());
  ASSERT_OK(conn.ExecuteFormat("CREATE DATABASE $0", client::kTableName.namespace_name()));

  ASSERT_OK(CreateSnapshotScheduleAndWaitSnapshot(
      "ysql." + client::kTableName.namespace_name(), kInterval, kRetention));
  std::string ns_id;
  {
    auto proxy = cluster_->GetLeaderMasterProxy<master::MasterDdlProxy>();
    master::GetNamespaceInfoRequestPB ns_req;
    master::GetNamespaceInfoResponsePB ns_resp;
    rpc::RpcController controller;
    auto* ns_identifier = ns_req.mutable_namespace_();
    ns_identifier->set_name(kTableName.namespace_name());
    ns_identifier->set_database_type(YQLDatabase::YQL_DATABASE_PGSQL);
    ASSERT_OK(proxy.GetNamespaceInfo(ns_req, &ns_resp, &controller));
    ASSERT_OK(ResponseStatus(ns_resp));
    ns_id = ns_resp.namespace_().id();
  }

  // Try and fail to create a snapshot in the same keyspace.
  auto res = CreateSnapshotSchedule(kInterval, kRetention, "ysql." + kTableName.namespace_name());
  ASSERT_FALSE(res.ok());
  ASSERT_STR_CONTAINS(res.ToString(), "already exists for the namespace " + ns_id);
}

void YbAdminSnapshotScheduleTestWithYsql::TestTransactionDuringPITR() {
  ASSERT_OK(PrepareCommon());
  std::string db_name = "test_db_name";
  std::string table_name = "test_table";
  ASSERT_OK(ASSERT_RESULT(PgConnect()).ExecuteFormat("CREATE DATABASE $0", db_name));
  auto schedule_id = ASSERT_RESULT(
      CreateSnapshotScheduleAndWaitSnapshot("ysql." + db_name, kInterval, kRetention));
  auto conn = ASSERT_RESULT(PgConnect(db_name));
  ASSERT_OK(conn.ExecuteFormat("CREATE TABLE $0 (key INT PRIMARY KEY, value INT)", table_name));
  ASSERT_OK(conn.ExecuteFormat("INSERT INTO $0 values (1, 1)", table_name));
  ASSERT_OK(conn.ExecuteFormat("INSERT INTO $0 values (2, 2)", table_name));
  ASSERT_OK(conn.ExecuteFormat("INSERT INTO $0 values (3, 3)", table_name));
  Timestamp pre_transaction_time(ASSERT_RESULT(WallClock()->Now()).time_point);
  ASSERT_OK(conn.StartTransaction(IsolationLevel::SNAPSHOT_ISOLATION));
  ASSERT_OK(conn.ExecuteFormat("UPDATE $0 SET value = 30 where key = 3", table_name));
  ASSERT_OK(RestoreSnapshotSchedule(schedule_id, pre_transaction_time));
  auto transaction_status = conn.CommitTransaction();
  ASSERT_NOK(transaction_status);
  auto row_value = ASSERT_RESULT(
      conn.FetchRow<int32_t>(Format("SELECT value from $0 where key = 3", table_name)));
  ASSERT_EQ(row_value, 3);
}

TEST_F(YbAdminSnapshotScheduleTestWithYsql, TransactionDuringPITR) {
  TestTransactionDuringPITR();
}

TEST_F(YbAdminSnapshotScheduleTestWithYsql, ListScheduleAfterDatabaseRename) {
  auto schedule_id = ASSERT_RESULT(PreparePg());

  // Verify the schedule shows the original database name.
  auto schedule = ASSERT_RESULT(GetSnapshotSchedule(schedule_id));
  auto& options = ASSERT_RESULT_REF(GetMember(schedule, "options"));
  auto filter = ASSERT_RESULT(GetMemberAsStr(options, "filter"));
  ASSERT_EQ(filter, Format("ysql.$0", client::kTableName.namespace_name()));

  // Rename the database. Must connect to a different DB since PG disallows renaming the current
  // one.
  constexpr std::string_view kNewName{"renamed_db"};
  auto conn = ASSERT_RESULT(PgConnect());
  ASSERT_OK(conn.ExecuteFormat(
      "ALTER DATABASE $0 RENAME TO $1", client::kTableName.namespace_name(), kNewName));

  // Verify the schedule now reflects the new database name.
  schedule = ASSERT_RESULT(GetSnapshotSchedule(schedule_id));
  auto& new_options = ASSERT_RESULT_REF(GetMember(schedule, "options"));
  auto new_filter = ASSERT_RESULT(GetMemberAsStr(new_options, "filter"));
  ASSERT_EQ(new_filter, Format("ysql.$0", kNewName));
}

class YbAdminSnapshotScheduleTestWithYsqlRepro23399 : public YbAdminSnapshotScheduleTestWithYsql {
 public:
  std::vector<std::string> ExtraTSFlags() override {
    return {
        "--TEST_stopactivetxns_sleep_in_abort_cb_ms=500"
        };
  }
};

TEST_F_EX(
    YbAdminSnapshotScheduleTestWithYsql, TransactionDuringPITRRepro23399,
    YbAdminSnapshotScheduleTestWithYsqlRepro23399) {
  TestTransactionDuringPITR();
}

class YbAdminSnapshotScheduleTestWithYsqlTransactionalDDL
    : public YbAdminSnapshotScheduleTestWithYsql {
 public:
  std::vector<std::string> ExtraMasterFlags() override {
    // To speed up tests.
    return { "--snapshot_coordinator_cleanup_delay_ms=1000",
             "--snapshot_coordinator_poll_interval_ms=500",
             "--enable_transactional_ddl_gc=true" };
  }
};

TEST_F_EX(YbAdminSnapshotScheduleTest, DisallowRestoreBeforeCreateFinishes,
          YbAdminSnapshotScheduleTestWithYsqlTransactionalDDL) {
  auto schedule_id = ASSERT_RESULT(PreparePg(YsqlColocationConfig::kDBColocated));

  auto conn = ASSERT_RESULT(PgConnect(kTableName.namespace_name()));
  ASSERT_OK(conn.ExecuteFormat("CREATE TABLE demo_new (id INT, name TEXT)"));

  auto time = ASSERT_RESULT(GetCurrentTime());
  ASSERT_OK(cluster_->SetFlagOnMasters("TEST_disable_ysql_ddl_txn_verification", "true"));
  ASSERT_OK(cluster_->SetFlagOnTServers("report_ysql_ddl_txn_status_to_master", "false"));
  ASSERT_OK(cluster_->SetFlagOnTServers(
      "ysql_ddl_transaction_wait_for_ddl_verification", "false"));
  ASSERT_OK(conn.ExecuteFormat("CREATE TABLE demo (id INT, name TEXT)"));

  ASSERT_NOK_STR_CONTAINS(
      RestoreSnapshotSchedule(schedule_id, time), "undergoing DDL verification");

  ASSERT_OK(cluster_->SetFlagOnMasters("TEST_disable_ysql_ddl_txn_verification", "false"));
}

// PITRs done on an xcluster consumer for an xcluster failover have different requirements. XCluster
// has a separate mechanism for coordinating DDLs on the consumer cluster, and this mechanism is
// responsible for rolling back DDLs during an xcluster failover. Because DDLs may be applied at the
// consumer cluster with different timestamps than at the source cluster, but DMLs at the consumer
// cluster use the same write timestamps as the source cluster, a regular PITR to both
// metadata and data on the consumer cluster could restore it to an inconsistent state that the
// producer cluster was never actually in.
// We test the slightly different behaviour of xcluster PITR using this class.
class YbAdminSnapshotScheduleXClusterRestoreTest : public YbAdminSnapshotScheduleTestWithYsql {
 public:
  std::vector<std::string> ExtraMasterFlags() override {
    return {"--TEST_skip_sys_catalog_tablet_restore=true"};
  }
};

// This test verifies that PITRs done for xcluster do not roll back regular DDLs.
TEST_F(YbAdminSnapshotScheduleXClusterRestoreTest, DoNotRollbackCreateTable) {
  ASSERT_OK(PrepareCommon());

  auto conn = ASSERT_RESULT(PgConnect());
  const std::string kNamespaceName = "test_db";
  ASSERT_OK(conn.ExecuteFormat("CREATE DATABASE $0", kNamespaceName));
  conn = ASSERT_RESULT(PgConnect(kNamespaceName));

  auto schedule_id = ASSERT_RESULT(
      CreateSnapshotScheduleAndWaitSnapshot("ysql." + kNamespaceName, kInterval, kRetention));

  auto time = ASSERT_RESULT(GetCurrentTime());

  ASSERT_OK(conn.ExecuteFormat("CREATE TABLE test_post (id INT)"));

  ASSERT_OK(RestoreSnapshotSchedule(schedule_id, time));

  auto row_value = ASSERT_RESULT(conn.FetchRow<int64_t>(Format("SELECT count(*) from test_post")));
  ASSERT_EQ(row_value, 0);
}

// This test verifies that PITRs done for xcluster do roll back DMLs.
TEST_F(YbAdminSnapshotScheduleXClusterRestoreTest, RollbackDMLs) {
  ASSERT_OK(PrepareCommon());

  auto conn = ASSERT_RESULT(PgConnect());
  const std::string kNamespaceName = "test_db";
  ASSERT_OK(conn.ExecuteFormat("CREATE DATABASE $0", kNamespaceName));
  conn = ASSERT_RESULT(PgConnect(kNamespaceName));

  auto schedule_id = ASSERT_RESULT(
      CreateSnapshotScheduleAndWaitSnapshot("ysql." + kNamespaceName, kInterval, kRetention));

  ASSERT_OK(conn.ExecuteFormat("CREATE TABLE test_table (id INT)"));

  ASSERT_OK(conn.ExecuteFormat("INSERT INTO test_table VALUES (1), (2), (3)"));

  auto time = ASSERT_RESULT(GetCurrentTime());

  ASSERT_OK(conn.ExecuteFormat("INSERT INTO test_table VALUES (4), (5), (6)"));

  ASSERT_OK(RestoreSnapshotSchedule(schedule_id, time));

  auto row_value = ASSERT_RESULT(conn.FetchRow<int64_t>(Format("SELECT count(*) from test_table")));
  ASSERT_EQ(row_value, 3);
}

// Sequences are tricky for xcluster PITR as sequence DDLs result in both pg catalog mutations and
// writes to the sequences_data table. XCluster's ddl replication mechanism is responsible for
// rolling back pg catalog mutations during failover but it does not modify the sequences_data
// table. So in this test we verify that sequence adds are not rolled back in pg but are rolled back
// in sequences_data.
TEST_F(YbAdminSnapshotScheduleXClusterRestoreTest, Sequences) {
  ASSERT_OK(PrepareCommon());

  auto conn = ASSERT_RESULT(PgConnect());
  const std::string kNamespaceName = "test_db";
  ASSERT_OK(conn.ExecuteFormat("CREATE DATABASE $0", kNamespaceName));
  conn = ASSERT_RESULT(PgConnect(kNamespaceName));

  auto schedule_id = ASSERT_RESULT(
      CreateSnapshotScheduleAndWaitSnapshot("ysql." + kNamespaceName, kInterval, kRetention));

  const std::string kPreSequence = "test_seq_pre";
  ASSERT_OK(conn.ExecuteFormat("CREATE SEQUENCE $0", kPreSequence));

  auto time = ASSERT_RESULT(GetCurrentTime());

  const std::string kPostSequence = "test_seq_post";
  ASSERT_OK(conn.ExecuteFormat("CREATE SEQUENCE $0", kPostSequence));

  ASSERT_OK(RestoreSnapshotSchedule(schedule_id, time));

  conn = ASSERT_RESULT(PgConnect(kNamespaceName));
  ASSERT_EQ(ASSERT_RESULT(conn.FetchRow<int64_t>(Format("SELECT nextval('$0')", kPreSequence))), 1);

  auto seq_val_result = conn.FetchRow<int64_t>(Format("SELECT nextval('$0')", kPostSequence));
  ASSERT_NOK(seq_val_result);
  // This error message indicates the sequence exists in the PG catalog but has no row in the docdb
  // table sequences_data. We expect this because xcluster restores do not touch the pg catalog but
  // they do the normal PITR flow on the sequences table.
  ASSERT_STR_CONTAINS(seq_val_result.status().ToString(), "Unable to find relation for sequence");
  // Sanity check querying a non-existant sequence produces a distinct error message.
  const std::string kNonExistantSequence = "dne_sequence";
  auto non_existant_seq_result =
      conn.FetchRow<int64_t>(Format("SELECT nextval('$0')", kNonExistantSequence));
  ASSERT_NOK(non_existant_seq_result);
  ASSERT_STR_CONTAINS(
      non_existant_seq_result.status().ToString(),
      Format("relation \"$0\" does not exist", kNonExistantSequence));
}

TEST_F_EX(
    YbAdminSnapshotScheduleTest, PitrShouldPreserveCloneSeqNo,
    YbAdminSnapshotScheduleTestWithYsql) {
  // Test that clone -> PITR -> clone works, and that the PITR does not reset the
  // clone_request_seq_no. Regression test for #30958.

  const std::string kSourceDb = "source_database";
  const std::string kClonedDb1 = "cloned_database_1";
  const std::string kClonedDb2 = "cloned_database_2";

  ASSERT_OK(PrepareCommon());
  ASSERT_OK(cluster_->SetFlagOnMasters("enable_db_clone", "true"));
  auto conn = ASSERT_RESULT(PgConnect());
  ASSERT_OK(conn.ExecuteFormat("CREATE DATABASE $0", kSourceDb));
  auto src_conn = ASSERT_RESULT(PgConnect(kSourceDb));
  ASSERT_OK(src_conn.Execute("CREATE TABLE test_table (key INT PRIMARY KEY, value TEXT)"));

  auto schedule_id = ASSERT_RESULT(CreateSnapshotScheduleAndWaitSnapshot(
      "ysql." + std::string(kSourceDb), kInterval, kRetention));

  for (int i = 1; i <= 10; i++) {
    ASSERT_OK(src_conn.ExecuteFormat("INSERT INTO test_table VALUES ($0, 'row_$0')", i));
  }

  // Need two timestamps so we can clone to t1 after PITR to t2 (t1 must be strictly before t2 to
  // avoid the forward restore check).
  Timestamp t1 = ASSERT_RESULT(GetCurrentTime());
  SleepFor(MonoDelta::FromMicroseconds(1));
  Timestamp t2 = ASSERT_RESULT(GetCurrentTime());

  // Clone at t2. The current clone's seq_no is 0 (used for idempotency and deduplication of clone
  // requests on a given source namespace).
  ASSERT_OK(CloneAndWait(
      "ysql." + kSourceDb, kClonedDb1, 2min /* timeout */, t2.ToFormattedString()));
  auto clone1_conn = ASSERT_RESULT(PgConnect(kClonedDb1));
  ASSERT_EQ(ASSERT_RESULT(clone1_conn.FetchRow<int64_t>(
      "SELECT COUNT(*) FROM test_table")), 10);

  // PITR should not reset the clone_request_seq_no, so the next clone should use the seq no 1.
  ASSERT_OK(RestoreSnapshotSchedule(schedule_id, t2));

  // Wait for PG to be ready after PITR (tserver PG processes restart during restore).
  ASSERT_OK(WaitFor([&]() -> Result<bool> {
    return PgConnect(kSourceDb).ok();
  }, 60s * kTimeMultiplier, "Wait for PG to be available after PITR"));

  // Clone again after PITR. This should succeed because it uses the next seq_no (1).
  // (If PITR had reset the clone_request_seq_no, this would fail because the clone_request_seq_no
  // would be 0, and this clone would be detected as a duplicate.)
  ASSERT_OK(CloneAndWait(
      "ysql." + kSourceDb, kClonedDb2, 2min /* timeout */, t1.ToFormattedString()));
  auto clone2_conn = ASSERT_RESULT(PgConnect(kClonedDb2));
  ASSERT_EQ(ASSERT_RESULT(clone2_conn.FetchRow<int64_t>(
      "SELECT COUNT(*) FROM test_table")), 10);
  ASSERT_EQ(ASSERT_RESULT(clone2_conn.FetchRow<std::string>(
      "SELECT value FROM test_table WHERE key = 1")), "row_1");
}

// PITR restore must not rewind per-DB next-OID below the max OID
// of HIDDEN tables that master still holds.
//
TEST_F(YbAdminSnapshotScheduleTestWithYsql, PgsqlNoOidCollisionAfterPitrWithHiddenTable) {
  auto schedule_id = ASSERT_RESULT(PreparePg());

  // Disable the TServer's per-DB OID prefetch cache so master's next_normal_pg_oid
  // advances by exactly one for every OID consumed by PG.
  //
  // With the default prefetch size (256), master jumps next_normal_pg_oid forward by 256 on the
  // first ReservePgsqlOids call - long before PG actually consumes those OIDs. PITR then rewinds
  // to that chunk-boundary value, which sits well above the hidden table's OID, so the collision
  // this test is trying to expose never occurs.
  ASSERT_OK(cluster_->SetFlagOnTServers("ysql_oid_cache_prefetch_size", "1"));

  auto conn = ASSERT_RESULT(PgConnect(client::kTableName.namespace_name()));

  // Helper to look up a table's PG OID.
  auto get_table_oid = [&conn](const std::string& relname) -> Result<int32_t> {
    return conn.FetchRow<int32_t>(
        Format("SELECT oid::int4 FROM pg_class WHERE relname='$0'", relname));
  };

  ASSERT_OK(conn.Execute("CREATE TABLE pre_snapshot (k INT PRIMARY KEY)"));
  auto pre_oid = ASSERT_RESULT(get_table_oid("pre_snapshot"));

  LOG(INFO) << "Noting restore time";
  auto time = ASSERT_RESULT(GetCurrentTime());

  ASSERT_OK(conn.Execute("CREATE TABLE post_snapshot_victim (k INT PRIMARY KEY)"));
  auto victim_oid = ASSERT_RESULT(get_table_oid("post_snapshot_victim"));
  ASSERT_GT(victim_oid, pre_oid) << "Sanity: victim allocated after pre_snapshot";

  ASSERT_OK(conn.Execute("DROP TABLE post_snapshot_victim"));

  ASSERT_OK(RestoreSnapshotSchedule(schedule_id, time));

  // Reconnect after restore - PG backends may take time to come back up.
  ASSERT_OK(WaitFor([this, &conn]() -> Result<bool> {
    auto result = PgConnect(client::kTableName.namespace_name());
    if (!result.ok()) {
      return false;
    }
    conn = std::move(*result);
    return true;
  }, 60s * kTimeMultiplier, "Reconnect to PG after PITR restore"));

  auto victim_visible = ASSERT_RESULT(conn.FetchRow<int64_t>(
      "SELECT COUNT(*) FROM pg_class WHERE relname='post_snapshot_victim'"));
  ASSERT_EQ(0, victim_visible) << "Hidden table should not be visible to PG after restore";

  // Restart all tablet servers to clear the per-process in-memory OID cache hint.
  //
  // PgClientServiceImpl on each TServer keeps an oid_chunk.next_oid high-water mark per database.
  // Even though Fast PITR correctly rewinds master's SysNamespaceEntryPB.next_normal_pg_oid in
  // DocDB, the TServer continues to send its pre-restore high-water mark as next_oid in
  // ReservePgsqlOidsRequestPB. Master then clamps the allocation to
  // std::max(master_state.next_normal_pg_oid, req->next_oid()), silently undoing the rewind on
  // the very first OID request after restore.
  LOG(INFO) << "Restarting tablet servers to clear in-memory OID cache hint";
  for (size_t i = 0; i != cluster_->num_tablet_servers(); ++i) {
    cluster_->tablet_server(i)->Shutdown();
    ASSERT_OK(cluster_->tablet_server(i)->Restart());
  }

  // Reconnect to PG: the postmaster is a child of the TServer and was killed with it.
  ASSERT_OK(WaitFor([this, &conn]() -> Result<bool> {
    auto result = PgConnect(client::kTableName.namespace_name());
    if (!result.ok()) {
      return false;
    }
    conn = std::move(*result);
    return true;
  }, 60s * kTimeMultiplier, "Reconnect to PG after TServer restart"));

  // Without the fix, this CREATE receives victim_oid and collides with the hidden
  // DocDB table (whose table ID is derived from that OID).
  ASSERT_OK(conn.Execute("CREATE TABLE post_restore_new (k INT PRIMARY KEY)"));
  auto new_oid = ASSERT_RESULT(get_table_oid("post_restore_new"));

  EXPECT_NE(new_oid, victim_oid)
      << "Post-restore CREATE reused a hidden table's OID";
  EXPECT_GT(new_oid, victim_oid)
      << "Next-OID counter should be above max hidden-table OID, "
      << "got " << new_oid << " vs hidden " << victim_oid;
}

TEST_F(YbAdminSnapshotScheduleTestWithYsql,
       PgsqlNoOidCollisionOnTruncateAfterPitrWithHiddenTable) {
  auto schedule_id = ASSERT_RESULT(PreparePg());

  // Disable the TServer's per-DB OID prefetch cache so master's next_normal_pg_oid
  // advances by exactly one for every OID consumed by PG. See the parallel comment in
  // PgsqlNoOidCollisionAfterPitrWithHiddenTable for why the default prefetch size masks
  // the collision this test is trying to expose.
  ASSERT_OK(cluster_->SetFlagOnTServers("ysql_oid_cache_prefetch_size", "1"));

  auto conn = ASSERT_RESULT(PgConnect(client::kTableName.namespace_name()));

  ASSERT_OK(conn.Execute("CREATE TABLE t (k INT PRIMARY KEY, v INT)"));
  ASSERT_OK(conn.Execute("INSERT INTO t SELECT i, i FROM generate_series(1,100) i"));

  LOG(INFO) << "Noting restore time";
  auto time = ASSERT_RESULT(GetCurrentTime());

  // Consume OIDs via a create/drop that leaves a hidden table.
  ASSERT_OK(conn.Execute("CREATE TABLE decoy (k INT PRIMARY KEY)"));
  auto decoy_oid = ASSERT_RESULT(conn.FetchRow<int32_t>(
      "SELECT oid::int4 FROM pg_class WHERE relname='decoy'"));
  ASSERT_OK(conn.Execute("DROP TABLE decoy"));

  ASSERT_OK(RestoreSnapshotSchedule(schedule_id, time));

  ASSERT_OK(WaitFor([this, &conn]() -> Result<bool> {
    auto result = PgConnect(client::kTableName.namespace_name());
    if (!result.ok()) {
      return false;
    }
    conn = std::move(*result);
    return true;
  }, 60s * kTimeMultiplier, "Reconnect to PG after PITR restore"));

  // Restart all tablet servers to clear the per-process in-memory OID cache hint. Without this,
  // PgClientServiceImpl's pre-restore oid_chunk.next_oid is sent as next_oid in
  // ReservePgsqlOidsRequestPB, and master clamps the allocation to
  // std::max(master_state.next_normal_pg_oid, req->next_oid()), silently undoing the PITR rewind.
  LOG(INFO) << "Restarting tablet servers to clear in-memory OID cache hint";
  for (size_t i = 0; i != cluster_->num_tablet_servers(); ++i) {
    cluster_->tablet_server(i)->Shutdown();
    ASSERT_OK(cluster_->tablet_server(i)->Restart());
  }

  // Reconnect to PG: the postmaster is a child of the TServer and was killed with it.
  ASSERT_OK(WaitFor([this, &conn]() -> Result<bool> {
    auto result = PgConnect(client::kTableName.namespace_name());
    if (!result.ok()) {
      return false;
    }
    conn = std::move(*result);
    return true;
  }, 60s * kTimeMultiplier, "Reconnect to PG after TServer restart"));

  // TRUNCATE internally creates a new DocDB table. On the buggy build this
  // collides with decoy's DocDB table ID (derived from its OID).
  ASSERT_OK(conn.Execute("SET statement_timeout = 60000"));
  ASSERT_OK(conn.Execute("TRUNCATE TABLE t"));

  auto row_count = ASSERT_RESULT(conn.FetchRow<int64_t>("SELECT COUNT(*) FROM t"));
  ASSERT_EQ(0, row_count);

  // New CREATE should also get an OID above decoy's.
  ASSERT_OK(conn.Execute("CREATE TABLE post_truncate_probe (k INT PRIMARY KEY)"));
  auto probe_oid = ASSERT_RESULT(conn.FetchRow<int32_t>(
      "SELECT oid::int4 FROM pg_class WHERE relname='post_truncate_probe'"));
  EXPECT_GT(probe_oid, decoy_oid)
      << "Post-TRUNCATE CREATE allocated an OID <= decoy's hidden table OID";
}

// Well above any healthy restore time, so that a restore which waits the delay out stays
// unambiguous on a slow machine.
constexpr int64_t kLongIntentsFlushMaxDelayMs = 60000;

class YbAdminSnapshotScheduleTestWithYsqlAndLongIntentsFlushDelay
    : public YbAdminSnapshotScheduleTestWithYsql {
 public:
  void UpdateMiniClusterOptions(ExternalMiniClusterOptions* opts) override {
    YbAdminSnapshotScheduleTestWithYsql::UpdateMiniClusterOptions(opts);
    opts->extra_tserver_flags.emplace_back(
        Format("--intents_flush_max_delay_ms=$0", kLongIntentsFlushMaxDelayMs));
  }
};

// A schedule's snapshots exclude hidden tables, so a restore has no snapshot for the tablet of a
// table that a DROP hid. It restores such a tablet in place, which tears its RocksDBs down with
// flush on shutdown enabled and waits for that flush. An unflushed transaction apply leaves the
// regular DB behind the intents memtable, so Tablet::IntentsDbFlushFilter defers the intents flush
// behind the regular DB; unless the filter short-circuits on rocksdb_shutdown_requested_, only
// intents_flush_max_delay_ms clears the deferral and the restore waits it out per such tablet.
TEST_F_EX(
    YbAdminSnapshotScheduleTestWithYsql, PitrRestoreDoesNotWaitOutIntentsFlushDelay,
    YbAdminSnapshotScheduleTestWithYsqlAndLongIntentsFlushDelay) {
  // A long interval keeps a periodic snapshot from landing between the transaction and the DROP,
  // so the restore creates its snapshot on demand, when the table is already hidden.
  auto schedule_id = ASSERT_RESULT(PreparePg(
      YsqlColocationConfig::kNotColocated, 300s /* interval */, 1200s /* retention */));
  auto conn = ASSERT_RESULT(PgConnect(client::kTableName.namespace_name()));

  ASSERT_OK(conn.Execute("CREATE TABLE t (k INT PRIMARY KEY, v INT) SPLIT INTO 1 TABLETS"));
  ASSERT_OK(conn.StartTransaction(IsolationLevel::SNAPSHOT_ISOLATION));
  ASSERT_OK(conn.Execute("INSERT INTO t SELECT i, i FROM generate_series(1,100) i"));
  ASSERT_OK(conn.CommitTransaction());
  // Nothing flushes after the apply, so its records and the intent removal stay in the memtables.
  ASSERT_OK(cluster_->WaitForAllIntentsApplied(30s * kTimeMultiplier));

  auto time = ASSERT_RESULT(GetCurrentTime());

  ASSERT_OK(conn.Execute("DROP TABLE t"));

  auto start = MonoTime::Now();
  auto restoration_id = ASSERT_RESULT(StartRestoreSnapshotSchedule(schedule_id, time));
  ASSERT_OK(WaitRestorationDone(
      restoration_id,
      MonoDelta::FromMilliseconds(3 * kLongIntentsFlushMaxDelayMs) * kTimeMultiplier));
  auto elapsed = MonoTime::Now() - start;
  LOG(INFO) << "Restore took " << elapsed;

  ASSERT_LT(elapsed, MonoDelta::FromMilliseconds(kLongIntentsFlushMaxDelayMs))
      << "the restored tablet's teardown flush waited out intents_flush_max_delay_ms";
}

// A PITR restore must not move a database's next-OID counters backwards. A TServer takes OIDs by
// advancing master's counter past a batch of them and caching that batch, so OIDs that master has
// given out but that nothing has used yet sit below the counter. Moving the counter back below
// them makes master give those same OIDs out again to whoever asks for OIDs next.
//
// Both OID spaces are checked by reserving directly from master, which is the call a TServer uses
// to fill its cache.
TEST_F(YbAdminSnapshotScheduleTestWithYsql, PgsqlPitrDoesNotRewindOidCounter) {
  constexpr uint32_t kOidsToReserve = 100;

  auto schedule_id = ASSERT_RESULT(PreparePg());

  // The OID counters live on the database's namespace entry in master's sys catalog.
  master::GetNamespaceInfoResponsePB namespace_info;
  ASSERT_OK(client_->GetNamespaceInfo(
      client::kTableName.namespace_name(), YQLDatabase::YQL_DATABASE_PGSQL, &namespace_info));
  const std::string& namespace_id = namespace_info.namespace_().id();

  struct ReservedOids {
    uint32_t first;      // First OID of the batch master gave out.
    uint32_t past_last;  // First OID master has not given out yet.
  };
  // Asking for next_oid 0 means master hands out from wherever its counter stands, rather than
  // from a position we supply, which is what makes a counter that moved backwards visible here.
  auto reserve_oids = [this, &namespace_id](bool use_secondary_space) -> Result<ReservedOids> {
    ReservedOids reserved;
    RETURN_NOT_OK(client_->ReservePgsqlOids(
        namespace_id, /*next_oid=*/0, kOidsToReserve, use_secondary_space, &reserved.first,
        &reserved.past_last));
    return reserved;
  };

  LOG(INFO) << "Noting restore time";
  auto time = ASSERT_RESULT(GetCurrentTime());

  // Reserved after the restore time, so a restore that moves the counters back forgets that these
  // OIDs were ever given out. A TServer that had asked for them would still be holding them.
  auto normal_before_restore = ASSERT_RESULT(reserve_oids(/*use_secondary_space=*/false));
  auto secondary_before_restore = ASSERT_RESULT(reserve_oids(/*use_secondary_space=*/true));

  ASSERT_OK(RestoreSnapshotSchedule(schedule_id, time));

  auto normal_after_restore = ASSERT_RESULT(reserve_oids(/*use_secondary_space=*/false));
  auto secondary_after_restore = ASSERT_RESULT(reserve_oids(/*use_secondary_space=*/true));

  EXPECT_GE(normal_after_restore.first, normal_before_restore.past_last)
      << "The restore moved the normal space counter backwards: master had already given out "
      << "every OID below " << normal_before_restore.past_last << ", then started again at "
      << normal_after_restore.first;
  EXPECT_GE(secondary_after_restore.first, secondary_before_restore.past_last)
      << "The restore moved the secondary space counter backwards: master had already given out "
      << "every OID below " << secondary_before_restore.past_last << ", then started again at "
      << secondary_after_restore.first;
}

// Fixture for the clone-with-multiple-colocation-parents repro. It relies on
// `TABLESPACE ts_x` on a colocated table promoting the table into a distinct
// implicit `colocation_<ts_x_oid>` tablegroup -- and therefore its own
// colocated parent table -- rather than being lumped into the database's
// single default colocated parent.
class YbAdminCloneColocationTablespaceTest : public YbAdminSnapshotScheduleTestWithLBYsql {
 public:
  void SetUp() override {
    YB_SKIP_TEST_IN_TSAN();
    YbAdminSnapshotScheduleTestWithLBYsql::SetUp();
  }

  void UpdateMiniClusterOptions(ExternalMiniClusterOptions* opts) override {
    YbAdminSnapshotScheduleTestWithLBYsql::UpdateMiniClusterOptions(opts);
    opts->extra_master_flags.emplace_back("--enable_db_clone=true");
  }
};

// In a colocated YSQL database, every distinct
// tablespace that backs at least one colocated relation gets its own
// implicit `colocation_<tablespace_oid>` tablegroup, and therefore its own
// colocated parent table on the source side. This test ensures the import snapshot workflow can
// handle multiple parent colocated tables.
TEST_F_EX(
    YbAdminSnapshotScheduleTest, ColocatedCloneWithMultipleTablespaces,
    YbAdminCloneColocationTablespaceTest) {
  const std::string kSourceDb = "src_db";
  const std::string kClonedDb = "cloned_db";

  ASSERT_OK(PrepareCommon());

  // Add tservers in three zones so a tablespace with a 3-replica zone-pinned
  // placement is satisfiable.
  ASSERT_OK(AddTServerInZone("z1", 4));
  ASSERT_OK(AddTServerInZone("z2", 5));
  ASSERT_OK(AddTServerInZone("z3", 6));

  auto conn = ASSERT_RESULT(PgConnect());
  ASSERT_OK(conn.ExecuteFormat("CREATE DATABASE $0 WITH COLOCATION = TRUE", kSourceDb));

  auto src_conn = ASSERT_RESULT(PgConnect(kSourceDb));

  // Two tablespaces backed by the same 3-zone placement. We just need the
  // tablespace OIDs to differ so each gets its own implicit colocation
  // tablegroup, the placements aren't important.
  const std::string kPlacementBlocks =
      "[{\"cloud\":\"c1\", \"region\":\"r1\", \"zone\":\"z1\", \"min_num_replicas\":1}, "
      "{\"cloud\":\"c1\", \"region\":\"r1\", \"zone\":\"z2\", \"min_num_replicas\":1}, "
      "{\"cloud\":\"c1\", \"region\":\"r1\", \"zone\":\"z3\", \"min_num_replicas\":1}]";
  ASSERT_OK(src_conn.ExecuteFormat(
      "CREATE TABLESPACE ts_a WITH (replica_placement="
      "'{\"num_replicas\": 3, \"placement_blocks\": $0}')",
      kPlacementBlocks));
  ASSERT_OK(src_conn.ExecuteFormat(
      "CREATE TABLESPACE ts_b WITH (replica_placement="
      "'{\"num_replicas\": 3, \"placement_blocks\": $0}')",
      kPlacementBlocks));

  // Partition `customer` and put each partition in a different tablespace. Each `TABLESPACE ts_x`
  // clause on a partition forces creation of a distinct implicit colocation_<ts_x_oid> tablegroup,
  // so the source DB ends up with three colocated parent tables (default + ts_a + ts_b).
  ASSERT_OK(src_conn.Execute(
      "CREATE TABLE customer (id INT, region INT, value TEXT, "
      "PRIMARY KEY (id, region)) PARTITION BY LIST (region)"));
  ASSERT_OK(src_conn.Execute(
      "CREATE TABLE customer_default PARTITION OF customer DEFAULT"));
  ASSERT_OK(src_conn.Execute(
      "CREATE TABLE customer_a PARTITION OF customer "
      "FOR VALUES IN (1, 2, 3) TABLESPACE ts_a"));
  ASSERT_OK(src_conn.Execute(
      "CREATE TABLE customer_b PARTITION OF customer "
      "FOR VALUES IN (4, 5, 6) TABLESPACE ts_b"));
  ASSERT_OK(src_conn.Execute(
      "INSERT INTO customer "
      "SELECT g, ((g - 1) % 7) + 0, 'v_' || g FROM generate_series(1, 60) g"));

  // Sanity-check that the source really has more than one colocation parent.
  // Each implicit tablegroup created above corresponds to one
  // `*.colocation.parent.*` table in the master catalog.
  ASSERT_GE(
      ASSERT_RESULT(src_conn.FetchRow<int64_t>(
          "SELECT count(*) FROM pg_yb_tablegroup WHERE grpname LIKE 'colocation_%'")),
      2);

  // Schedule must exist and cover restore_at for `clone_namespace` to work.
  auto schedule_id = ASSERT_RESULT(CreateSnapshotScheduleAndWaitSnapshot(
      "ysql." + kSourceDb, kInterval, kRetention));

  Timestamp restore_at = ASSERT_RESULT(GetCurrentTime());

  ASSERT_OK(CloneAndWait(
      "ysql." + kSourceDb, kClonedDb, 2min /* timeout */,
      restore_at.ToFormattedString()));

  auto clone_conn = ASSERT_RESULT(PgConnect(kClonedDb));
  ASSERT_EQ(ASSERT_RESULT(clone_conn.FetchRow<int64_t>("SELECT COUNT(*) FROM customer")), 60);
  for (const auto& comparison_query :
       {"SELECT COUNT(*) FROM customer WHERE region IN (1, 2, 3)",
        "SELECT COUNT(*) FROM customer WHERE region IN (4, 5, 6)"}) {
    auto actual = ASSERT_RESULT(clone_conn.FetchRow<int64_t>(comparison_query));
    auto expected = ASSERT_RESULT(src_conn.FetchRow<int64_t>(comparison_query));
    ASSERT_EQ(actual, expected);
  }
  // Sanity check that the target contains more than 1 colocation target.
  ASSERT_GE(
      ASSERT_RESULT(clone_conn.FetchRow<int64_t>(
          "SELECT count(*) FROM pg_yb_tablegroup WHERE grpname LIKE 'colocation_%'")),
      2);
}

class YbAdminCloneVectorIndexRestartTest : public YbAdminSnapshotScheduleTestWithYsql {
 protected:
  static constexpr std::string_view kSourceDb = "source_db";
  static constexpr std::string_view kCloneDb = "clone_db";
  static constexpr int kNumRowsPerTable = 16;

  Status PopulateSourceDbWithVectorIndexes(pgwrapper::PGConn&& conn) {
    return PopulateSourceDbWithVectorIndexes(conn);
  }

  Status PopulateSourceDbWithVectorIndexes(pgwrapper::PGConn& conn) {
    constexpr int kDim = 3;
    RETURN_NOT_OK(conn.Execute("CREATE EXTENSION vector"));
    RETURN_NOT_OK(conn.ExecuteFormat(
        "CREATE TABLE t (id bigserial PRIMARY KEY, embedding vector($0))", kDim));
    // Rows are filled with a length-`kDim` literal "[i,i,...,i]" so we do not need to plumb a
    // multi-dimensional value through ExecuteFormat (which only takes scalar args).
    for (int i = 0; i < kNumRowsPerTable; ++i) {
      std::string vec = "[";
      for (int k = 0; k < kDim; ++k) {
        if (k) vec += ',';
        vec += std::to_string(i);
      }
      vec += "]";
      RETURN_NOT_OK(conn.ExecuteFormat(
          "INSERT INTO t (embedding) VALUES ('$0')", vec));
    }
    RETURN_NOT_OK(conn.Execute(
        "CREATE INDEX idx_dim100_cosine ON t USING ybhnsw (embedding vector_cosine_ops)"));
    return Status::OK();
  }

  Status RollingRestartMasters() {
    for (size_t i = 0; i < cluster_->num_masters(); ++i) {
      auto* m = cluster_->master(i);
      LOG(INFO) << "Rolling restart: shutting down master " << i << " (" << m->id() << ")";
      m->Shutdown();
      RETURN_NOT_OK(m->Restart());
      // Wait for a master leader to be re-elected (and committed) before moving on to the next
      // master in the rolling sequence; otherwise the next Shutdown could land on the only
      // remaining quorum member and stall the cluster.
      RETURN_NOT_OK(WaitFor(
          [this]() -> Result<bool> {
            auto idx = cluster_->GetLeaderMasterIndex();
            return idx.ok();
          },
          60s * kTimeMultiplier,
          Format("Waiting for master leader after restart of master $0", i)));
    }
    return Status::OK();
  }
};

TEST_F_EX(
    YbAdminSnapshotScheduleTest, CloneVectorIndexThenRollingRestartMasters,
    YbAdminCloneVectorIndexRestartTest) {
  ASSERT_OK(PrepareCommon());

  // 1. Create a plain (non-colocated) source database and populate it with vector indexes.
  ASSERT_OK(ASSERT_RESULT(PgConnect()).ExecuteFormat("CREATE DATABASE $0", kSourceDb));
  ASSERT_OK(PopulateSourceDbWithVectorIndexes(ASSERT_RESULT(PgConnect(std::string{kSourceDb}))));

  // 2. Create a snapshot schedule on the source database and wait for the first snapshot.
  //    `CREATE DATABASE ... TEMPLATE` clones from the schedule's latest complete snapshot.
  ASSERT_OK(
      CreateSnapshotScheduleAndWaitSnapshot(Format("ysql.$0", kSourceDb), kInterval, kRetention));

  // 3. Clone via `CREATE DATABASE ... TEMPLATE`.
  ASSERT_OK(ASSERT_RESULT(PgConnect())
                .ExecuteFormat("CREATE DATABASE $0 TEMPLATE $1", kCloneDb, kSourceDb));

  // 4. Rolling restart of all masters.
  ASSERT_OK(RollingRestartMasters());

  // 5. Confirm that both the source and the clone are still queryable.
  {
    auto src_conn = ASSERT_RESULT(PgConnect(std::string{kSourceDb}));
    auto src_count = ASSERT_RESULT(src_conn.FetchRow<int64_t>("SELECT count(*) FROM t"));
    ASSERT_EQ(src_count, kNumRowsPerTable);

    auto clone_conn = ASSERT_RESULT(PgConnect(std::string{kCloneDb}));
    auto clone_count = ASSERT_RESULT(clone_conn.FetchRow<int64_t>("SELECT count(*) FROM t"));
    ASSERT_EQ(clone_count, kNumRowsPerTable);
  }
}

class YbAdminSnapshotScheduleTestWithYsqlObjectLocks : public YbAdminSnapshotScheduleTestWithYsql {
 public:
  void UpdateMiniClusterOptions(ExternalMiniClusterOptions* opts) override {
    YbAdminSnapshotScheduleTestWithYsql::UpdateMiniClusterOptions(opts);
    for (auto* flags : {&opts->extra_master_flags, &opts->extra_tserver_flags}) {
      flags->insert(flags->end(), {
          "--ysql_yb_ddl_transaction_block_enabled=true",
          "--enable_object_locking_for_table_locks=true",
          "--ysql_enable_concurrent_ddl=true"});
    }
  }

 protected:
  static constexpr auto kPauseFlag = "TEST_pause_restore_after_ddl_verification_check";

  Result<pgwrapper::PGConn> CreateReferencedTable() {
    auto conn = VERIFY_RESULT(PgConnect(client::kTableName.namespace_name()));
    RETURN_NOT_OK(conn.Execute("CREATE TABLE t (id INT PRIMARY KEY)"));
    return conn;
  }

  // Restores to restore_at with CREATE TABLE t2 open on conn. t2 references t, so the DDL also
  // locks t, which CheckDdlLocksReleased tests. The restore rejects a namespace with DDL
  // verification in progress, so t2 is created after that check but before the restore starts.
  // before_restore runs right before the restore starts.
  Status RestoreDuringTableCreate(
      const std::string& schedule_id, Timestamp restore_at, pgwrapper::PGConn& conn,
      const std::function<Status()>& before_restore = {}) {
    RETURN_NOT_OK(cluster_->SetFlagOnMasters(kPauseFlag, "true"));
    auto paused = cluster_->GetMasterLogWaiter(Format("Pausing due to flag $0", kPauseFlag));
    auto restoration_id_future = std::async(std::launch::async, [this, &schedule_id, restore_at] {
      return StartRestoreSnapshotSchedule(schedule_id, restore_at);
    });
    // Runs before the future's destructor, which would otherwise block on the paused restore.
    auto unpause = ScopeExit([this] {
      WARN_NOT_OK(cluster_->SetFlagOnMasters(kPauseFlag, "false"), "Failed to unpause restore");
    });
    RETURN_NOT_OK(paused.WaitFor(60s * kTimeMultiplier));
    RETURN_NOT_OK(conn.Execute("BEGIN"));
    RETURN_NOT_OK(conn.Execute("CREATE TABLE t2 (k INT PRIMARY KEY, id INT REFERENCES t (id))"));
    if (before_restore) {
      RETURN_NOT_OK(before_restore());
    }
    RETURN_NOT_OK(cluster_->SetFlagOnMasters(kPauseFlag, "false"));
    return WaitRestorationDone(VERIFY_RESULT(restoration_id_future.get()), 40s * kTimeMultiplier);
  }

  // Checks that the restore removed t2 and that CREATE TABLE t2 no longer holds its object locks.
  Status CheckDdlLocksReleased(MonoTime start) {
    // PITR may restart PG backends.
    std::optional<pgwrapper::PGConn> conn;
    RETURN_NOT_OK(WaitFor([this, &conn]() -> Result<bool> {
      auto result = PgConnect(client::kTableName.namespace_name());
      if (!result.ok()) {
        return false;
      }
      conn.emplace(std::move(*result));
      return true;
    }, 60s * kTimeMultiplier, "Reconnect to PG after PITR restore"));
    RETURN_NOT_OK(conn->ExecuteFormat("SET statement_timeout = $0", 60000 * kTimeMultiplier));
    RETURN_NOT_OK(conn->Execute("CREATE TABLE after_pitr (k INT PRIMARY KEY)"));
    // Conflicts with any lock CREATE TABLE t2 still holds on t.
    RETURN_NOT_OK(conn->Execute("BEGIN"));
    RETURN_NOT_OK(conn->Execute("LOCK TABLE t IN ACCESS EXCLUSIVE MODE"));
    RETURN_NOT_OK(conn->Execute("COMMIT"));
    SCHECK(MonoTime::Now() - start < 120s * kTimeMultiplier, IllegalState,
           "DDL after the restore took too long");
    auto num_tables = VERIFY_RESULT(conn->FetchRow<int64_t>(
        "SELECT COUNT(*) FROM pg_class WHERE relname = 't2'"));
    SCHECK_EQ(num_tables, 0, IllegalState, "Restore did not remove t2");
    return Status::OK();
  }
};

// Aborting a CREATE TABLE whose colocated table the restore removed must still complete its DDL
// verification and release its object locks.
TEST_F_EX(
    YbAdminSnapshotScheduleTest, PgsqlPitrDuringColocatedTableCreate,
    YbAdminSnapshotScheduleTestWithYsqlObjectLocks) {
  auto schedule_id = ASSERT_RESULT(PreparePg(YsqlColocationConfig::kDBColocated));
  auto conn = ASSERT_RESULT(CreateReferencedTable());
  auto time = ASSERT_RESULT(GetCurrentTime());
  ASSERT_OK(RestoreDuringTableCreate(schedule_id, time, conn));

  // If the restore leaves the DDL unverified, its object locks stay held and the LOCK TABLE in
  // CheckDdlLocksReleased times out.
  const auto start = MonoTime::Now();
  // PITR may have killed the backend, which also aborts the transaction.
  WARN_NOT_OK(conn.Execute("ROLLBACK"), "ROLLBACK after PITR failed");
  ASSERT_OK(CheckDdlLocksReleased(start));
}

// When a backend dies, the tserver releases its DDL's object locks without waiting for DDL
// verification. The master ignores that release while the DDL is registered for verification, so
// after a restore removes the DDL's table the master must release the locks itself.
TEST_F_EX(
    YbAdminSnapshotScheduleTest, PgsqlPitrDuringColocatedTableCreateReleaseIgnored,
    YbAdminSnapshotScheduleTestWithYsqlObjectLocks) {
  auto schedule_id = ASSERT_RESULT(PreparePg(YsqlColocationConfig::kDBColocated));
  auto conn = ASSERT_RESULT(CreateReferencedTable());
  auto time = ASSERT_RESULT(GetCurrentTime());
  const auto backend_pid = ASSERT_RESULT(conn.FetchRow<int32_t>("SELECT pg_backend_pid()"));

  // Keep the master from verifying the DDL, and so releasing its locks, before the restore.
  ASSERT_OK(cluster_->SetFlagOnMasters("TEST_disable_ysql_ddl_txn_verification", "true"));
  ASSERT_OK(cluster_->SetFlagOnMasters("vmodule", "object_lock_info_manager=1"));
  ASSERT_OK(RestoreDuringTableCreate(schedule_id, time, conn, [this, backend_pid] {
    // Created here because a daemon has one log listener, which the pause waiter would replace.
    auto release_ignored = cluster_->GetMasterLogWaiter("Ignoring release request");
    // SIGKILL, so the backend does not abort the transaction itself, which waits for verification.
    SCHECK_EQ(kill(backend_pid, SIGKILL), 0, IllegalState, "Failed to kill backend");
    return release_ignored.WaitFor(30s * kTimeMultiplier);
  }));
  ASSERT_OK(cluster_->SetFlagOnMasters("TEST_disable_ysql_ddl_txn_verification", "false"));

  ASSERT_OK(CheckDdlLocksReleased(MonoTime::Now()));
}

}  // namespace yb::tools
