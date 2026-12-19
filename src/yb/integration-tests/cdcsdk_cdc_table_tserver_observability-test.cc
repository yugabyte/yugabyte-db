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

// What a tserver shows of the CDC table: the statistics of its CDC table pollers, and its
// /cdc-table page and /api/v1/cdc-table.

#include <algorithm>
#include <functional>
#include <optional>
#include <set>
#include <string>
#include <vector>

#include <rapidjson/document.h>

#include "yb/common/entity_ids.h"

#include "yb/integration-tests/cdcsdk_cdc_table_slot_test_base.h"
#include "yb/integration-tests/path_handlers_util.h"

#include "yb/master/sys_catalog_constants.h"

#include "yb/tserver/mini_tablet_server.h"
#include "yb/tserver/tablet_server.h"
#include "yb/tserver/xcluster_consumer_if.h"
#include "yb/tserver/xcluster_poller_stats.h"

#include "yb/util/faststring.h"
#include "yb/util/monotime.h"
#include "yb/util/status_log.h"

DECLARE_bool(enable_xcluster_stat_collection);
DECLARE_uint32(replication_failure_delay_exponent);
DECLARE_bool(TEST_cdc_table_output_client_fail_writes);
DECLARE_bool(TEST_xcluster_simulate_get_changes_response_error);

namespace yb::cdc {

class CDCSDKCdcTableTserverObservabilityTest : public CDCSDKCdcTableSlotTest {
 public:
  void SetUp() override {
    CDCSDKCdcTableSlotTest::SetUp();
    // On whatever the run's defaults are: the last poll time and the status of a poller come from
    // the poll history.
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_enable_xcluster_stat_collection) = true;
    // A poller that fails retries within 2^8 ms, so that it recovers soon after a test stops
    // failing it.
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_replication_failure_delay_exponent) = 8;
  }

  // The statistics of the tablet's CDC table poller, from the tserver that runs it.
  Result<CdcTablePollerStats> PollerStats(const TabletId& tablet_id) {
    for (size_t i = 0; i < test_cluster()->num_tablet_servers(); ++i) {
      auto* tserver = test_cluster()->mini_tablet_server(i);
      auto* consumer = tserver->is_started() ? tserver->server()->GetXClusterConsumer() : nullptr;
      if (!consumer) {
        continue;
      }
      const auto stats = consumer->GetCdcTableStats();
      for (const auto& stream : stats.streams) {
        for (const auto& poller : stream.pollers) {
          if (poller.poll.producer_tablet_id == tablet_id) {
            return poller;
          }
        }
      }
    }
    return STATUS_FORMAT(NotFound, "No CDC table poller of tablet $0", tablet_id);
  }

  // Waits until the statistics of the tablet's poller meet the condition, and returns them.
  Result<CdcTablePollerStats> WaitForPollerStats(
      const TabletId& tablet_id, const std::string& description,
      const std::function<bool(const CdcTablePollerStats&)>& condition) {
    std::optional<CdcTablePollerStats> result;
    RETURN_NOT_OK(LoggedWaitFor(
        [&] {
          auto stats = PollerStats(tablet_id);
          if (!stats.ok() || !condition(*stats)) {
            return false;
          }
          result = std::move(*stats);
          return true;
        },
        kTimeout, description));
    return std::move(*result);
  }

  Result<CdcTablePollerStats> WaitForRowsWritten(const TabletId& tablet_id, uint64_t rows) {
    return WaitForPollerStats(
        tablet_id, Format("Wait for the poller of tablet $0 to write $1 rows", tablet_id, rows),
        [rows](const CdcTablePollerStats& stats) { return stats.progress.rows_written >= rows; });
  }

  std::string TserverUrl(size_t tserver_index, const std::string& path) {
    return Format(
        "http://$0$1",
        AsString(test_cluster()->mini_tablet_server(tserver_index)->bound_http_addr()), path);
  }

  Result<std::string> FetchPage(size_t tserver_index, const std::string& path) {
    faststring body;
    RETURN_NOT_OK(
        integration_tests::path_handlers_util::GetUrl(TserverUrl(tserver_index, path), &body));
    return body.ToString();
  }

  // What /api/v1/cdc-table of the tserver returns.
  Result<rapidjson::Document> CdcTableJson(size_t tserver_index) {
    const auto body = VERIFY_RESULT(FetchPage(tserver_index, "/api/v1/cdc-table"));
    rapidjson::Document json;
    SCHECK(
        !json.Parse(body.c_str(), body.length()).HasParseError() && json.IsObject(), IllegalState,
        Format("Not a JSON object: $0", body));
    return json;
  }

  // The entry of the stream in what CdcTableJson returned, null if it has none.
  static const rapidjson::Value* FindStream(
      const rapidjson::Document& json, const xrepl::StreamId& stream_id) {
    for (const auto& stream : json["streams"].GetArray()) {
      if (stream_id.ToString() == stream["stream_id"].GetString()) {
        return &stream;
      }
    }
    return nullptr;
  }

  // The tablets other than the sys catalog tablet that the pollers of the stream entry poll.
  static std::set<TabletId> PolledTabletsInJson(const rapidjson::Value& stream) {
    std::set<TabletId> result;
    for (const auto& poller : stream["pollers"].GetArray()) {
      if (!poller["is_sys_catalog"].GetBool()) {
        result.insert(poller["tablet_id"].GetString());
      }
    }
    return result;
  }

  // Fails the polls or the applies of the poller of the only tablet of t1 by setting the flag,
  // which fails them with a status that names the flag. The poller counts them in `failures` and
  // not in `other_failures`, and has the failure as its last error, also once it has recovered.
  void TestFailures(
      bool* fail_flag, const std::string& flag_name, uint64_t CdcTablePollerProgress::*failures,
      uint64_t CdcTablePollerProgress::*other_failures) {
    auto conn = ASSERT_RESULT(SetUpPublishedTable(1 /* num_tablets */));
    const auto tablet_ids = ASSERT_RESULT(TabletIds("t1"));
    ASSERT_EQ(tablet_ids.size(), 1);
    const auto& tablet_id = tablet_ids[0];
    ASSERT_OK(InsertRows(conn, "t1", 1, 10));
    const auto before = ASSERT_RESULT(WaitForRowsWritten(tablet_id, 10));
    ASSERT_TRUE(before.poll.status.ok()) << before.poll.status;

    const auto failed_from = MonoTime::Now();
    ANNOTATE_UNPROTECTED_WRITE(*fail_flag) = true;
    ASSERT_OK(InsertRows(conn, "t1", 11, 20));
    const auto failing = ASSERT_RESULT(WaitForPollerStats(
        tablet_id, Format("Wait for the poller of tablet $0 to fail", tablet_id),
        [&](const CdcTablePollerStats& stats) {
          return stats.progress.*failures >= before.progress.*failures + 3;
        }));
    ASSERT_STR_CONTAINS(failing.progress.last_error.ToString(), flag_name);
    ASSERT_GE(failing.progress.last_error_time, failed_from);
    ASSERT_FALSE(failing.poll.status.ok());
    ASSERT_EQ(failing.progress.*other_failures, before.progress.*other_failures);
    ASSERT_EQ(failing.progress.rows_written, 10);
    ASSERT_EQ(ASSERT_RESULT(CountChanges(conn)), 10);

    ANNOTATE_UNPROTECTED_WRITE(*fail_flag) = false;
    ASSERT_OK(WaitForChanges(conn, 20));
    const auto recovered = ASSERT_RESULT(WaitForPollerStats(
        tablet_id, Format("Wait for the poller of tablet $0 to recover", tablet_id),
        [](const CdcTablePollerStats& stats) {
          // The poll that the last failure was in has ended, and another has begun.
          return stats.progress.rows_written >= 20 && stats.poll.status.ok() &&
                 stats.poll.last_poll_time > stats.progress.last_error_time;
        }));
    ASSERT_EQ(recovered.progress.rows_written, 20);
    // The last error stays, with the time of the last failure.
    ASSERT_STR_CONTAINS(recovered.progress.last_error.ToString(), flag_name);
    ASSERT_GE(recovered.progress.last_error_time, failing.progress.last_error_time);
    ASSERT_GE(recovered.progress.*failures, failing.progress.*failures);
    ASSERT_EQ(recovered.progress.*other_failures, before.progress.*other_failures);
  }
};

// The statistics of a poller follow what it polls and writes: the rows and their bytes, the
// checkpoint and the safe time move with the writes to its tablet, and the safe time of an idle
// tablet stays close to the clock.
TEST_F(CDCSDKCdcTableTserverObservabilityTest, PollerStatsFollowWrites) {
  // One tablet, so that every row goes through the same poller.
  auto conn = ASSERT_RESULT(SetUpPublishedTable(1 /* num_tablets */));
  const auto table = ASSERT_RESULT(GetTestTable("t1"));
  ASSERT_EQ(table.tablet_ids.size(), 1);
  const auto& tablet_id = table.tablet_ids[0];

  ASSERT_OK(InsertRows(conn, "t1", 1, 10));
  ASSERT_OK(WaitForChanges(conn, 10));
  const auto first = ASSERT_RESULT(WaitForRowsWritten(tablet_id, 10));
  ASSERT_EQ(first.progress.rows_written, 10);
  ASSERT_GT(first.progress.bytes_written, 0);
  // The response also has the BEGIN and the COMMIT of the transaction.
  ASSERT_GE(first.poll.records_received, 10);
  ASSERT_GT(first.poll.mbs_received, 0);
  ASSERT_EQ(first.poll.state, "Running");
  ASSERT_TRUE(first.poll.status.ok()) << first.poll.status;
  ASSERT_FALSE(first.is_sys_catalog);
  ASSERT_EQ(first.table_ids, std::vector<TableId>{table.table_id});
  ASSERT_TRUE(first.progress.checkpoint.valid());
  ASSERT_TRUE(first.progress.safe_time.is_valid());
  ASSERT_TRUE(first.poll.last_poll_time.Initialized());
  ASSERT_LT(MonoTime::Now() - first.poll.last_poll_time, MonoDelta(10s * kTimeMultiplier));

  ASSERT_RESULT(WaitForPollerStats(
      tablet_id, "Wait for the safe time of the poller to be close to the clock",
      [this](const CdcTablePollerStats& stats) {
        return stats.progress.safe_time.is_valid() &&
               ClusterNow().PhysicalDiff(stats.progress.safe_time) <
                   MonoDelta(5s * kTimeMultiplier);
      }));

  ASSERT_OK(InsertRows(conn, "t1", 11, 20));
  const auto second = ASSERT_RESULT(WaitForRowsWritten(tablet_id, 20));
  ASSERT_EQ(second.progress.rows_written, 20);
  ASSERT_GT(second.progress.bytes_written, first.progress.bytes_written);
  ASSERT_GT(second.poll.records_received, first.poll.records_received);
  ASSERT_GT(second.progress.checkpoint, first.progress.checkpoint);
  ASSERT_GT(second.progress.safe_time, first.progress.safe_time);
  ASSERT_GE(second.poll.last_poll_time, first.poll.last_poll_time);
}

TEST_F(CDCSDKCdcTableTserverObservabilityTest, ApplyFailuresAndLastError) {
  ASSERT_NO_FATALS(TestFailures(
      &FLAGS_TEST_cdc_table_output_client_fail_writes, "TEST_cdc_table_output_client_fail_writes",
      &CdcTablePollerProgress::apply_failures, &CdcTablePollerProgress::poll_failures));
}

TEST_F(CDCSDKCdcTableTserverObservabilityTest, PollFailuresAndLastError) {
  ASSERT_NO_FATALS(TestFailures(
      &FLAGS_TEST_xcluster_simulate_get_changes_response_error,
      "TEST_xcluster_simulate_get_changes_response_error",
      &CdcTablePollerProgress::poll_failures, &CdcTablePollerProgress::apply_failures));
}

// A tserver that ran pollers restarts. The pollers that start in their place, there or on the
// tservers that lead the tablets now, report statistics, and the restarted tserver serves the
// page with the registry it got again.
TEST_F(CDCSDKCdcTableTserverObservabilityTest, StatsAfterTserverRestart) {
  auto conn = ASSERT_RESULT(SetUpPublishedTable());
  stream_id_ = ASSERT_RESULT(InternalStream())->StreamId();
  const auto tablet_ids = ASSERT_RESULT(TabletIds("t1"));
  ASSERT_OK(InsertRows(conn, "t1", 1, 30));
  ASSERT_OK(WaitForChanges(conn, 30));

  size_t tserver_index = 0;
  ASSERT_OK(LoggedWaitFor(
      [&] {
        auto polled = PolledTabletsByTserver();
        for (const auto index : RestartableTservers()) {
          if (!polled[index].empty()) {
            tserver_index = index;
            return true;
          }
        }
        return false;
      },
      kTimeout, "Wait for a tserver that can be restarted to poll a tablet of t1"));

  StopTserver(tserver_index);
  ASSERT_OK(StartTserver(tserver_index));
  ASSERT_OK(WaitForPollersOfCurrentTablets("t1"));
  const auto restarted = ClusterNow();

  // A poller that started after the restart counts from zero, and the leaders may still move, so
  // rows go to every tablet until each poller has written some.
  int next_id = 31;
  ASSERT_OK(LoggedWaitFor(
      [&] {
        // A leader change can fail the statement.
        WARN_NOT_OK(InsertRows(conn, "t1", next_id, next_id + 29), "Insert failed");
        next_id += 30;
        for (const auto& tablet_id : tablet_ids) {
          const auto stats = PollerStats(tablet_id);
          if (!stats.ok() || stats->poll.state != "Running" || !stats->poll.status.ok() ||
              !stats->poll.last_poll_time.Initialized() || !stats->progress.checkpoint.valid() ||
              !stats->progress.safe_time.is_valid() || stats->progress.safe_time <= restarted ||
              stats->progress.rows_written == 0 || stats->progress.bytes_written == 0) {
            return false;
          }
        }
        return true;
      },
      kTimeout, "Wait for the pollers of t1 to report what they wrote after the restart"));

  ASSERT_OK(LoggedWaitFor(
      [&]() -> Result<bool> {
        const auto json = VERIFY_RESULT(CdcTableJson(tserver_index));
        const auto* stream = FindStream(json, stream_id_);
        return json["registry_version"].GetUint64() > 0 && stream &&
               (*stream)["cdc_safe_time"].IsObject() &&
               (*stream)["catalog_safe_time"].IsObject() &&
               PolledTabletsInJson(*stream) == PolledTabletsByTserver()[tserver_index];
      },
      kTimeout, "Wait for the restarted tserver to show the stream and its pollers"));
  ASSERT_STR_CONTAINS(
      ASSERT_RESULT(FetchPage(tserver_index, "/cdc-table")), stream_id_.ToString());
}

// The page and the JSON of each tserver have the internal stream of the database with its
// registry version, polled table and safe times, and the tablets that the tserver polls.
TEST_F(CDCSDKCdcTableTserverObservabilityTest, CdcTablePageAndJson) {
  using integration_tests::path_handlers_util::GetHtmlTableRows;
  ASSERT_OK(SetUpCluster());
  auto conn = ASSERT_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
  ASSERT_OK(CreateTestTable(conn, "t1"));
  ASSERT_OK(conn.Execute("CREATE PUBLICATION pub FOR TABLE t1"));

  // No database has a slot, so none is polled.
  ASSERT_STR_CONTAINS(
      ASSERT_RESULT(FetchPage(0, "/cdc-table")), "CDC table polling is not enabled");
  {
    const auto json = ASSERT_RESULT(CdcTableJson(0));
    ASSERT_TRUE(json["streams"].GetArray().Empty());
  }

  stream_id_ = ASSERT_RESULT(CreateSlotOfInternalStream());
  const auto stream_id = stream_id_.ToString();
  const auto database_oid = ASSERT_RESULT(DatabaseOid(conn));
  const auto namespace_id = GetPgsqlNamespaceId(database_oid);
  const auto table = ASSERT_RESULT(GetTestTable("t1"));
  const std::set<TabletId> table_tablets(table.tablet_ids.begin(), table.tablet_ids.end());
  ASSERT_OK(InsertRows(conn, "t1", 1, 30));
  ASSERT_OK(WaitForChanges(conn, 30));
  ASSERT_OK(WaitForPollersOfCurrentTablets("t1"));
  ASSERT_OK(LoggedWaitFor(
      [&] { return SysCatalogPollingTservers().size() == 1; }, kTimeout,
      "Wait for one tserver to poll the sys catalog tablet"));
  ASSERT_OK(LoggedWaitFor(
      [&] {
        for (size_t i = 0; i < test_cluster()->num_tablet_servers(); ++i) {
          auto* consumer = test_cluster()->mini_tablet_server(i)->server()->GetXClusterConsumer();
          if (!consumer) {
            return false;
          }
          const auto stats = consumer->GetCdcTableStats();
          const auto it = std::ranges::find(
              stats.streams, stream_id, &CdcTableStreamStats::stream_id);
          if (it == stats.streams.end() || !it->cdc_safe_time.is_valid() ||
              !it->catalog_safe_time.is_valid()) {
            return false;
          }
        }
        return true;
      },
      kTimeout, "Wait for every tserver to have the safe times of the stream"));

  auto polled_by_tserver = PolledTabletsByTserver();
  const auto sys_catalog_tservers = SysCatalogPollingTservers();
  std::set<TabletId> tablets_in_json;
  std::set<TableId> cdc_table_ids;
  for (size_t i = 0; i < test_cluster()->num_tablet_servers(); ++i) {
    SCOPED_TRACE(Format("On tserver $0", i));
    auto* consumer = test_cluster()->mini_tablet_server(i)->server()->GetXClusterConsumer();
    // The master sends a registry with a new version whenever what is polled changes.
    const auto min_registry_version = consumer->cdc_table_registry_version();
    ASSERT_GT(min_registry_version, 0);

    const auto json = ASSERT_RESULT(CdcTableJson(i));
    const auto registry_version = json["registry_version"].GetUint64();
    ASSERT_GE(registry_version, min_registry_version);
    ASSERT_LE(registry_version, consumer->cdc_table_registry_version());
    const auto* stream = FindStream(json, stream_id_);
    ASSERT_NE(stream, nullptr);
    ASSERT_EQ(std::string((*stream)["namespace_id"].GetString()), namespace_id);
    const TableId cdc_table_id = (*stream)["cdc_table_id"].GetString();
    cdc_table_ids.insert(cdc_table_id);
    std::set<TableId> polled_table_ids;
    for (const auto& table_id : (*stream)["polled_table_ids"].GetArray()) {
      polled_table_ids.insert(table_id.GetString());
    }
    ASSERT_EQ(polled_table_ids, std::set<TableId>{table.table_id});
    for (const auto* name : {"cdc_safe_time", "catalog_safe_time"}) {
      const auto& safe_time = (*stream)[name];
      ASSERT_TRUE(safe_time.IsObject()) << name;
      ASSERT_GT(safe_time["hybrid_time"].GetUint64(), 0) << name;
      ASSERT_FALSE(std::string(safe_time["time"].GetString()).empty()) << name;
      ASSERT_LT(safe_time["lag_ms"].GetInt64(), ToMilliseconds(kTimeout)) << name;
    }

    size_t sys_catalog_pollers = 0;
    for (const auto& poller : (*stream)["pollers"].GetArray()) {
      const std::string tablet_id = poller["tablet_id"].GetString();
      SCOPED_TRACE(Format("Poller of tablet $0", tablet_id));
      ASSERT_EQ(std::string(poller["state"].GetString()), "Running");
      ASSERT_TRUE(poller["checkpoint"].IsObject());
      ASSERT_TRUE(poller["safe_time"].IsObject());
      const auto table_ids = poller["table_ids"].GetArray();
      if (poller["is_sys_catalog"].GetBool()) {
        ASSERT_EQ(tablet_id, master::kSysCatalogTabletId);
        ASSERT_TRUE(table_ids.Empty());
        ++sys_catalog_pollers;
      } else {
        ASSERT_EQ(table_ids.Size(), 1);
        ASSERT_EQ(std::string(table_ids[0].GetString()), table.table_id);
        tablets_in_json.insert(tablet_id);
      }
    }
    ASSERT_EQ(PolledTabletsInJson(*stream), polled_by_tserver[i]);
    ASSERT_EQ(
        sys_catalog_pollers, static_cast<size_t>(std::ranges::count(sys_catalog_tservers, i)));

    const auto url = TserverUrl(i, "/cdc-table");
    // The columns are those of HandleCdcTablePage.
    const auto stream_rows = ASSERT_RESULT(GetHtmlTableRows(url, "cdc_table_streams"));
    const auto row_it = std::ranges::find_if(stream_rows, [&stream_id](const auto& row) {
      return row.size() > 1 && row[1] == stream_id;
    });
    ASSERT_TRUE(row_it != stream_rows.end());
    const auto& row = *row_it;
    ASSERT_EQ(row.size(), 12);
    ASSERT_EQ(row[0], namespace_id);
    ASSERT_EQ(row[2], cdc_table_id);
    ASSERT_GE(std::stoull(row[3]), registry_version);
    ASSERT_EQ(row[4], table.table_id);
    // The hybrid times of the CDC safe time and of the catalog safe time.
    ASSERT_GT(std::stoull(row[6]), 0);
    ASSERT_GT(std::stoull(row[9]), 0);

    std::set<TabletId> tablets_in_page;
    const auto poller_rows = ASSERT_RESULT(GetHtmlTableRows(url, "cdc_table_pollers"));
    for (const auto& poller_row : poller_rows) {
      ASSERT_EQ(poller_row.size(), 22);
      ASSERT_EQ(poller_row[1], stream_id);
      if (poller_row[4] == "false") {
        tablets_in_page.insert(poller_row[2]);
      }
    }
    ASSERT_EQ(tablets_in_page, polled_by_tserver[i]);
  }
  ASSERT_EQ(tablets_in_json, table_tablets);
  // The CDC table of the database is the same table on every tserver.
  ASSERT_EQ(cdc_table_ids.size(), 1);
  ASSERT_FALSE(cdc_table_ids.begin()->empty());
}

}  // namespace yb::cdc
