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

// The Prometheus metrics of the CDC table: those of the tablets polled on the internal stream,
// which a tserver computes as it does xCluster's, and those of a slot, which its walsender reports
// to the tserver it runs on.

#include "yb/cdc/cdc_service.h"
#include "yb/cdc/cdc_service.proxy.h"
#include "yb/cdc/xrepl_metrics.h"

#include "yb/integration-tests/cdcsdk_cdc_table_system_test_base.h"

#include "yb/master/catalog_entity_info.h"

#include "yb/rpc/rpc_controller.h"

#include "yb/tablet/tablet_peer.h"

#include "yb/tserver/ts_tablet_manager.h"

#include "yb/util/curl_util.h"
#include "yb/util/metrics.h"
#include "yb/util/string_util.h"

DECLARE_int32(update_metrics_interval_ms);
DECLARE_uint32(ysql_yb_cdc_table_slot_stats_report_interval_ms);

namespace yb::cdc {

class CDCSDKCdcTableMetricsTest : public CDCSDKCdcTableSystemTest {
 public:
  void SetUp() override {
    CDCSDKCdcTableSystemTest::SetUp();
    // Both default to 15 s. Short, so that a metric follows what a test does within seconds.
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_update_metrics_interval_ms) = 1000;
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_yb_cdc_table_slot_stats_report_interval_ms) = 1000;
  }

  // Lags are compared with this: far above what a healthy stream shows, and far below what one
  // that is stuck for the length of a test's wait shows.
  static inline const MonoDelta kSmallLag = 10s * kTimeMultiplier;

  static int64_t Micros(MonoDelta delta) { return delta.ToMicroseconds(); }

  CDCServiceImpl* CdcService(size_t tserver_index) {
    return CDCService(test_cluster()->mini_tablet_server(tserver_index)->server());
  }

  Result<xrepl::StreamId> InternalStreamId() { return VERIFY_RESULT(InternalStream())->StreamId(); }

  // The stream of the slot itself, which only its slot entry in cdc_state is of.
  Result<xrepl::StreamId> SlotStreamId(const std::string& slot_name) {
    auto& catalog_manager = *VERIFY_RESULT(LeaderCatalogManager());
    for (const auto& stream_id : catalog_manager.GetAllXReplStreamIds()) {
      auto stream = catalog_manager.GetXReplStreamInfo(stream_id);
      if (stream.ok() && (*stream)->GetCdcsdkYsqlReplicationSlotName().ToString() == slot_name) {
        return stream_id;
      }
    }
    return STATUS_FORMAT(NotFound, "No stream of slot $0", slot_name);
  }

  // The metrics of the tablet on the internal stream, on the tserver that leads the tablet, where
  // its poller runs.
  Result<std::shared_ptr<xrepl::CdcTableStreamTabletMetrics>> InternalStreamTabletMetrics(
      const TabletId& tablet_id) {
    const auto stream_id = VERIFY_RESULT(InternalStreamId());
    for (size_t i = 0; i < test_cluster()->num_tablet_servers(); ++i) {
      auto* tserver = test_cluster()->mini_tablet_server(i);
      if (!tserver->is_started()) {
        continue;
      }
      auto tablet_peer = tserver->server()->tablet_manager()->LookupTablet(tablet_id);
      if (!tablet_peer ||
          tablet_peer->LeaderStatus() != consensus::LeaderStatus::LEADER_AND_READY) {
        continue;
      }
      return CdcService(i)->GetCdcTableStreamTabletMetrics(
          *tablet_peer, stream_id, CreateMetricsEntityIfNotFound::kFalse);
    }
    return STATUS_FORMAT(NotFound, "No leader of tablet $0", tablet_id);
  }

  // Waits until every tablet of the table has been polled with a response that had records.
  Status WaitForTabletsPolledWithRecords(const std::string& table_name) {
    return LoggedWaitFor(
        [&]() -> Result<bool> {
          for (const auto& tablet_id : VERIFY_RESULT(TabletIds(table_name))) {
            auto metrics = InternalStreamTabletMetrics(tablet_id);
            if (!metrics.ok() || (*metrics)->rpc_payload_bytes_responded->TotalCount() == 0) {
              return false;
            }
          }
          return true;
        },
        kTimeout, Format("Wait for the tablets of $0 to be polled with records", table_name));
  }

  // The metrics that the tserver publishes for the slot, or null if it publishes none.
  std::shared_ptr<xrepl::CdcTableSlotMetrics> SlotMetrics(
      size_t tserver_index, const xrepl::StreamId& slot_stream_id) {
    return CdcService(tserver_index)->TEST_GetCdcTableSlotMetrics(slot_stream_id);
  }

  // Waits for the tserver to publish the metrics of the slot, or to stop publishing them.
  Status WaitForSlotMetrics(
      size_t tserver_index, const xrepl::StreamId& slot_stream_id, bool published) {
    return LoggedWaitFor(
        [&] { return (SlotMetrics(tserver_index, slot_stream_id) != nullptr) == published; },
        kTimeout,
        Format(
            "Wait for tserver $0 to $1 the metrics of slot $2", tserver_index,
            published ? "publish" : "stop publishing", slot_stream_id));
  }

  // What a walsender on the tserver reports for the slot. Without totals, as in the first report
  // of a walsender. Returns the totals of the slot after the report.
  Result<std::pair<uint64_t, uint64_t>> ReportSlotStats(
      size_t tserver_index, const xrepl::StreamId& slot_stream_id, HybridTime last_sent_time,
      std::optional<std::pair<uint64_t, uint64_t>> totals = std::nullopt, bool exiting = false) {
    CDCServiceProxy proxy(
        &test_client()->proxy_cache(),
        HostPort::FromBoundEndpoint(
            test_cluster()->mini_tablet_server(tserver_index)->bound_rpc_addr()));
    ReportCdcTableSlotStatsRequestPB req;
    req.set_stream_id(slot_stream_id.ToString());
    req.set_last_sent_time(last_sent_time.ToUint64());
    if (totals) {
      req.set_change_event_count(totals->first);
      req.set_traffic_sent(totals->second);
    }
    req.set_active_pid(1000 + tserver_index);
    req.set_walsender_exiting(exiting);
    ReportCdcTableSlotStatsResponsePB resp;
    rpc::RpcController rpc;
    rpc.set_timeout(kTimeout);
    RETURN_NOT_OK(proxy.ReportCdcTableSlotStats(req, &resp, &rpc));
    if (resp.has_error()) {
      return StatusFromPB(resp.error().status());
    }
    return std::pair{resp.change_event_count(), resp.traffic_sent()};
  }

  // The slot's entry in cdc_state.
  Result<CDCStateTableEntry> SlotEntry(const xrepl::StreamId& slot_stream_id) {
    auto cdc_state_table = MakeCDCStateTable(test_client());
    auto entry = VERIFY_RESULT(cdc_state_table.TryFetchEntry(
        {kCDCSDKSlotEntryTabletId, slot_stream_id}, CDCStateTableEntrySelector().IncludeData()));
    SCHECK(entry, NotFound, Format("No entry of slot $0", slot_stream_id));
    return *entry;
  }

  // The lines of the tserver's Prometheus output that are of the metric.
  Result<std::vector<std::string>> PrometheusLines(
      size_t tserver_index, const std::string& metric_name) {
    EasyCurl curl;
    faststring buf;
    RETURN_NOT_OK(curl.FetchURL(
        Format(
            "http://$0/prometheus-metrics",
            test_cluster()->mini_tablet_server(tserver_index)->bound_http_addr()),
        &buf));
    std::vector<std::string> result;
    for (const auto& line : StringSplit(buf.ToString(), '\n')) {
      if (line.starts_with(metric_name + "{")) {
        result.push_back(line);
      }
    }
    return result;
  }
};

// The tablets polled on the internal stream have the metrics that an xCluster stream has, under
// their own entity and with a cdc_ prefix, and not the CDCSDK metrics of a slot of the virtual WAL.
TEST_F(CDCSDKCdcTableMetricsTest, InternalStreamTabletMetrics) {
  auto conn = ASSERT_RESULT(SetUpStreamedTable());
  const auto stream_id = ASSERT_RESULT(InternalStreamId());
  const auto table_id = ASSERT_RESULT(GetTestTable("t1")).table_id;

  ASSERT_OK(InsertRows(conn, "t1", 1, 100));
  ASSERT_OK(WaitForChanges(conn, 100, ASSERT_RESULT(TableFilter("t1"))));
  ASSERT_OK(WaitForTabletsPolledWithRecords("t1"));

  for (const auto& tablet_id : ASSERT_RESULT(TabletIds("t1"))) {
    SCOPED_TRACE(tablet_id);
    const auto metrics = ASSERT_RESULT(InternalStreamTabletMetrics(tablet_id));
    ASSERT_EQ(ASSERT_RESULT(metrics->TEST_GetAttribute("table_id")), table_id);
    ASSERT_EQ(ASSERT_RESULT(metrics->TEST_GetAttribute("stream_id")), stream_id.ToString());

    ASSERT_GT(metrics->rpc_payload_bytes_responded->TotalSum(), 0);
    ASSERT_GT(metrics->last_read_hybridtime->value(), 0);
    ASSERT_GT(metrics->last_read_physicaltime->value(), 0);
    ASSERT_GT(metrics->last_getchanges_time->value(), 0);
    ASSERT_GT(metrics->cdc_getchanges_total_processing_latency->TotalCount(), 0);
    // The reads are part of the call.
    ASSERT_GE(
        metrics->cdc_getchanges_total_processing_latency->TotalSum(),
        metrics->cdc_wal_read_time->TotalSum() + metrics->cdc_intent_read_time->TotalSum());
    ASSERT_GT(metrics->cdc_wal_read_time->TotalSum(), 0);
  }

  // Once the pollers have caught up they get empty responses, which count as heartbeats and
  // leave a lag of 1, as for an xCluster stream.
  ASSERT_OK(LoggedWaitFor(
      [&]() -> Result<bool> {
        for (const auto& tablet_id : VERIFY_RESULT(TabletIds("t1"))) {
          const auto metrics = VERIFY_RESULT(InternalStreamTabletMetrics(tablet_id));
          if (metrics->rpc_heartbeats_responded->value() == 0 ||
              metrics->async_replication_sent_lag_micros->value() != 1 ||
              metrics->async_replication_committed_lag_micros->value() != 1) {
            return false;
          }
        }
        return true;
      },
      kTimeout, "Wait for the pollers to have caught up"));

  // The stream is a CDCSDK stream, but has none of the metrics of one.
  for (size_t i = 0; i < test_cluster()->num_tablet_servers(); ++i) {
    for (const auto& tablet_id : ASSERT_RESULT(TabletIds("t1"))) {
      auto tablet_peer =
          test_cluster()->mini_tablet_server(i)->server()->tablet_manager()->LookupTablet(
              tablet_id);
      if (tablet_peer) {
        ASSERT_NOK(CdcService(i)->GetCDCSDKTabletMetrics(
            *tablet_peer, stream_id, CreateMetricsEntityIfNotFound::kFalse));
      }
    }
  }
}

// A transaction that the pollers read from intents shows in the time spent reading intents.
TEST_F(CDCSDKCdcTableMetricsTest, InternalStreamIntentReadTime) {
  auto conn = ASSERT_RESULT(SetUpStreamedTable(1 /* num_tablets */));
  const auto tablet_id = ASSERT_RESULT(TabletIds("t1")).front();

  // Large enough to be applied from intents rather than in one batch with its commit.
  ASSERT_OK(conn.Execute("BEGIN"));
  for (int i = 0; i < 10; ++i) {
    ASSERT_OK(InsertRows(conn, "t1", i * 100 + 1, i * 100 + 100));
  }
  ASSERT_OK(conn.Execute("COMMIT"));
  ASSERT_OK(WaitForChanges(conn, 1000, ASSERT_RESULT(TableFilter("t1"))));

  const auto metrics = ASSERT_RESULT(InternalStreamTabletMetrics(tablet_id));
  ASSERT_GT(metrics->cdc_intent_read_time->TotalSum(), 0);
}

// While a tablet is not polled, the time since its last GetChanges grows, and so does its lag as
// it takes writes: the lag is that of the last record sent behind the last record written, as for
// an xCluster stream. The tablets that are polled are not affected. The lag goes once the tablet
// is polled again.
TEST_F(CDCSDKCdcTableMetricsTest, InternalStreamLagOfTabletNotPolled) {
  auto conn = ASSERT_RESULT(SetUpStreamedTable());
  int num_rows = 100;
  ASSERT_OK(InsertRows(conn, "t1", 1, num_rows));
  ASSERT_OK(WaitForChanges(conn, num_rows, ASSERT_RESULT(TableFilter("t1"))));
  ASSERT_OK(WaitForTabletsPolledWithRecords("t1"));

  const auto tablet_ids = ASSERT_RESULT(TabletIds("t1"));
  const auto& paused_tablet = tablet_ids.front();
  PausePollerOf(paused_tablet);
  const auto pause_start = MonoTime::Now();

  const MonoDelta wait = 5s * kTimeMultiplier;
  ASSERT_OK(LoggedWaitFor(
      [&]() -> Result<bool> {
        // To every tablet, so that the paused one keeps getting records that are not sent.
        RETURN_NOT_OK(InsertRows(conn, "t1", num_rows + 1, num_rows + 20));
        num_rows += 20;
        const auto metrics = VERIFY_RESULT(InternalStreamTabletMetrics(paused_tablet));
        return metrics->time_since_last_getchanges->value() > Micros(wait) &&
               metrics->async_replication_sent_lag_micros->value() > Micros(wait) &&
               metrics->async_replication_committed_lag_micros->value() > Micros(wait);
      },
      kTimeout, "Wait for the lag of the tablet that is not polled"));
  {
    const auto metrics = ASSERT_RESULT(InternalStreamTabletMetrics(paused_tablet));
    // Not more than the pause, which bounds how far back the last poll and the last record are.
    const auto max_lag = Micros((MonoTime::Now() - pause_start) + kSmallLag);
    ASSERT_LT(metrics->time_since_last_getchanges->value(), max_lag);
    ASSERT_LT(metrics->async_replication_sent_lag_micros->value(), max_lag);
  }
  for (size_t i = 1; i < tablet_ids.size(); ++i) {
    const auto metrics = ASSERT_RESULT(InternalStreamTabletMetrics(tablet_ids[i]));
    ASSERT_LT(metrics->time_since_last_getchanges->value(), Micros(wait));
    ASSERT_LT(metrics->async_replication_sent_lag_micros->value(), Micros(wait));
  }

  ResumePollers();
  ASSERT_OK(WaitForChanges(conn, num_rows, ASSERT_RESULT(TableFilter("t1"))));
  ASSERT_OK(LoggedWaitFor(
      [&]() -> Result<bool> {
        const auto metrics = VERIFY_RESULT(InternalStreamTabletMetrics(paused_tablet));
        return metrics->time_since_last_getchanges->value() < Micros(wait) &&
               metrics->async_replication_sent_lag_micros->value() < Micros(wait);
      },
      kTimeout, "Wait for the lag to go once the tablet is polled again"));
}

// Prometheus gets one series per table of the stream, not one per stream as for xCluster: the
// stream has every polled table of the database.
TEST_F(CDCSDKCdcTableMetricsTest, InternalStreamMetricsArePerTableInPrometheus) {
  auto conn = ASSERT_RESULT(SetUpStreamedTable());
  ASSERT_OK(CreateTestTable(conn, "t2"));
  ASSERT_OK(conn.Execute("ALTER PUBLICATION pub ADD TABLE t2"));
  ASSERT_OK(WaitForPolling(ASSERT_RESULT(GetTestTable("t2")), true /* polled */));
  ASSERT_OK(InsertRows(conn, "t1", 1, 100));
  ASSERT_OK(InsertRows(conn, "t2", 1, 100));
  ASSERT_OK(WaitForTabletsPolledWithRecords("t1"));
  ASSERT_OK(WaitForTabletsPolledWithRecords("t2"));

  const auto stream_id = ASSERT_RESULT(InternalStreamId()).ToString();
  std::set<TableId> expected_table_ids{
      ASSERT_RESULT(GetTestTable("t1")).table_id, ASSERT_RESULT(GetTestTable("t2")).table_id};

  // A gauge is aggregated when it is scraped, a counter and an event stats as they change.
  for (const std::string metric_name :
       {"cdc_async_replication_sent_lag_micros", "cdc_rpc_heartbeats_responded",
        "cdc_getchanges_total_processing_latency_count"}) {
    SCOPED_TRACE(metric_name);
    std::set<TableId> table_ids;
    for (size_t i = 0; i < test_cluster()->num_tablet_servers(); ++i) {
      std::set<TableId> table_ids_of_tserver;
      for (const auto& line : ASSERT_RESULT(PrometheusLines(i, metric_name))) {
        SCOPED_TRACE(line);
        ASSERT_STR_CONTAINS(line, "metric_type=\"cdc_table_stream\"");
        ASSERT_STR_CONTAINS(line, Format("stream_id=\"$0\"", stream_id));
        ASSERT_STR_CONTAINS(line, Format("namespace_name=\"$0\"", test_namespace_name));
        for (const auto& table_id : expected_table_ids) {
          if (line.find(Format("table_id=\"$0\"", table_id)) != std::string::npos) {
            // One series per table, however many of its tablets the tserver leads.
            ASSERT_TRUE(table_ids_of_tserver.insert(table_id).second);
          }
        }
      }
      table_ids.insert(table_ids_of_tserver.begin(), table_ids_of_tserver.end());
    }
    ASSERT_EQ(table_ids, expected_table_ids);
  }

  // Nothing of the stream is published as a CDCSDK metric.
  for (size_t i = 0; i < test_cluster()->num_tablet_servers(); ++i) {
    for (const auto& line : ASSERT_RESULT(PrometheusLines(i, "cdcsdk_sent_lag_micros"))) {
      ASSERT_STR_NOT_CONTAINS(line, stream_id);
    }
  }
}

// A tserver that stops leading a tablet stops publishing its metrics, and the new leader, where
// the tablet's new poller runs, publishes them.
TEST_F(CDCSDKCdcTableMetricsTest, InternalStreamMetricsAcrossTserverRestart) {
  auto conn = ASSERT_RESULT(SetUpStreamedTable());
  const auto stream_id = ASSERT_RESULT(InternalStreamId());
  ASSERT_OK(InsertRows(conn, "t1", 1, 100));
  ASSERT_OK(WaitForChanges(conn, 100, ASSERT_RESULT(TableFilter("t1"))));
  ASSERT_OK(WaitForTabletsPolledWithRecords("t1"));

  const auto restarted = RestartableTservers().front();
  StopTserver(restarted);
  ASSERT_OK(InsertRows(conn, "t1", 101, 200));
  ASSERT_OK(WaitForChanges(conn, 200, ASSERT_RESULT(TableFilter("t1"))));
  // Every tablet has a leader among the other tservers, with metrics from its new poller.
  for (const auto& tablet_id : ASSERT_RESULT(TabletIds("t1"))) {
    ASSERT_OK(LoggedWaitFor(
        [&] {
          auto metrics = InternalStreamTabletMetrics(tablet_id);
          return metrics.ok() && (*metrics)->last_getchanges_time->value() > 0;
        },
        kTimeout, Format("Wait for the metrics of tablet $0 on its new leader", tablet_id)));
  }

  ASSERT_OK(StartTserver(restarted));
  ASSERT_OK(InsertRows(conn, "t1", 201, 300));
  ASSERT_OK(WaitForChanges(conn, 300, ASSERT_RESULT(TableFilter("t1"))));
  // The restarted tserver publishes the metrics of the tablets it leads, and of no other: a
  // follower has none, also after the periodic update has run.
  SleepFor(3s * kTimeMultiplier);
  auto* tserver = test_cluster()->mini_tablet_server(restarted);
  for (const auto& tablet_id : ASSERT_RESULT(TabletIds("t1"))) {
    SCOPED_TRACE(tablet_id);
    auto tablet_peer = tserver->server()->tablet_manager()->LookupTablet(tablet_id);
    ASSERT_TRUE(tablet_peer);
    const auto metrics = CdcService(restarted)->GetCdcTableStreamTabletMetrics(
        *tablet_peer, stream_id, CreateMetricsEntityIfNotFound::kFalse);
    if (tablet_peer->LeaderStatus() != consensus::LeaderStatus::LEADER_AND_READY) {
      ASSERT_NOK(metrics);
    }
  }
  for (const auto& tablet_id : ASSERT_RESULT(TabletIds("t1"))) {
    ASSERT_OK(LoggedWaitFor(
        [&] {
          auto metrics = InternalStreamTabletMetrics(tablet_id);
          return metrics.ok() && (*metrics)->last_getchanges_time->value() > 0;
        },
        kTimeout, Format("Wait for the metrics of tablet $0", tablet_id)));
  }
}

// The metrics of the tablets go on being computed across a restart of the master, which the
// pollers get the tablets to poll from.
TEST_F(CDCSDKCdcTableMetricsTest, InternalStreamMetricsAcrossMasterRestart) {
  auto conn = ASSERT_RESULT(SetUpStreamedTable());
  ASSERT_OK(InsertRows(conn, "t1", 1, 100));
  ASSERT_OK(WaitForChanges(conn, 100, ASSERT_RESULT(TableFilter("t1"))));
  ASSERT_OK(WaitForTabletsPolledWithRecords("t1"));

  std::map<TabletId, uint64_t> bytes_before;
  for (const auto& tablet_id : ASSERT_RESULT(TabletIds("t1"))) {
    bytes_before[tablet_id] = ASSERT_RESULT(InternalStreamTabletMetrics(tablet_id))
                                  ->rpc_payload_bytes_responded->TotalSum();
  }

  ASSERT_OK(StopAndStartMaster(2s * kTimeMultiplier));
  conn = ASSERT_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
  ASSERT_OK(InsertRows(conn, "t1", 101, 200));
  ASSERT_OK(WaitForChanges(conn, 200, ASSERT_RESULT(TableFilter("t1"))));

  for (const auto& tablet_id : ASSERT_RESULT(TabletIds("t1"))) {
    ASSERT_OK(LoggedWaitFor(
        [&]() -> Result<bool> {
          const auto metrics = VERIFY_RESULT(InternalStreamTabletMetrics(tablet_id));
          return metrics->rpc_payload_bytes_responded->TotalSum() > bytes_before[tablet_id] &&
                 metrics->async_replication_sent_lag_micros->value() <
                     Micros(kSmallLag);
        },
        kTimeout, Format("Wait for tablet $0 to be polled after the restart", tablet_id)));
  }
}

// The tserver that a slot's walsender runs on publishes the slot's metrics, from what the
// walsender reports: the changes and bytes it sent, and how far behind now it has sent and its
// client has confirmed.
TEST_F(CDCSDKCdcTableMetricsTest, SlotMetricsFromWalsender) {
  auto conn = ASSERT_RESULT(SetUpStreamedTable());
  const auto slot_stream_id = ASSERT_RESULT(SlotStreamId("slot1"));
  const auto pg_ts = test_cluster_.pg_ts_idx_;

  Client client{"slot1"};
  ASSERT_OK(StartClient(&client));
  constexpr int kNumRows = 100;
  for (int i = 1; i <= kNumRows; ++i) {
    ASSERT_OK(conn.ExecuteFormat("INSERT INTO t1 VALUES ($0, 'a')", i));
  }
  ASSERT_OK(WaitForAllStreamed(conn, "t1", &client, kTimeout));

  ASSERT_OK(WaitForSlotMetrics(pg_ts, slot_stream_id, true /* published */));
  const auto metrics = SlotMetrics(pg_ts, slot_stream_id);
  ASSERT_EQ(ASSERT_RESULT(metrics->TEST_GetAttribute("slot_name")), "slot1");
  ASSERT_EQ(ASSERT_RESULT(metrics->TEST_GetAttribute("stream_id")), slot_stream_id.ToString());
  ASSERT_EQ(ASSERT_RESULT(metrics->TEST_GetAttribute("namespace_name")), test_namespace_name);

  // Each row is a transaction of its own: a BEGIN, a change and a COMMIT.
  ASSERT_OK(LoggedWaitFor(
      [&] { return metrics->cdcsdk_change_event_count->value() >= 3 * kNumRows; }, kTimeout,
      "Wait for the walsender to report what it sent"));
  ASSERT_EQ(metrics->cdcsdk_change_event_count->value(), 3 * kNumRows);
  ASSERT_GT(metrics->cdcsdk_traffic_sent->value(), kNumRows);

  // The client confirms every second, and the walsender reports every second.
  ASSERT_OK(LoggedWaitFor(
      [&] {
        return metrics->cdcsdk_sent_lag_micros->value() < Micros(kSmallLag) &&
               std::cmp_less(metrics->cdcsdk_flush_lag->value(), Micros(kSmallLag));
      },
      kTimeout, "Wait for the lags of the slot to be small"));

  // No other tserver publishes anything for the slot.
  for (size_t i = 0; i < test_cluster()->num_tablet_servers(); ++i) {
    if (i != pg_ts) {
      ASSERT_EQ(SlotMetrics(i, slot_stream_id), nullptr);
    }
  }

  // The totals are kept with the slot, by the tserver that hosts the walsender.
  const auto entry = ASSERT_RESULT(SlotEntry(slot_stream_id));
  ASSERT_EQ(
      entry.slot_host_tserver,
      test_cluster()->mini_tablet_server(pg_ts)->server()->permanent_uuid());
  ASSERT_EQ(entry.slot_change_event_count, 3 * kNumRows);
  ASSERT_EQ(
      entry.slot_traffic_sent, static_cast<uint64_t>(metrics->cdcsdk_traffic_sent->value()));

  // In Prometheus, as the metrics of a slot of the virtual WAL are.
  const auto lines = ASSERT_RESULT(PrometheusLines(pg_ts, "cdcsdk_change_event_count"));
  ASSERT_EQ(lines.size(), 1);
  ASSERT_STR_CONTAINS(lines.front(), "slot_name=\"slot1\"");
  ASSERT_STR_CONTAINS(lines.front(), Format("stream_id=\"$0\"", slot_stream_id));
  ASSERT_STR_CONTAINS(lines.front(), Format(" $0 ", 3 * kNumRows));
  // The expiry time of a slot of the virtual WAL has no counterpart: the lag says the same.
  ASSERT_TRUE(ASSERT_RESULT(PrometheusLines(pg_ts, "cdcsdk_expiry_time_ms")).empty());

  KillClient(&client, SIGINT);
}

// A slot whose client has confirmed everything, in a database without writes, follows the CDC
// safe time: its lags stay small rather than grow from its last transaction, and its restart time
// moves, so that it does not hold back what is kept for it. Nothing is lost or sent twice for it.
TEST_F(CDCSDKCdcTableMetricsTest, IdleSlotFollowsTheSafeTime) {
  auto conn = ASSERT_RESULT(SetUpStreamedTable());
  const auto slot_stream_id = ASSERT_RESULT(SlotStreamId("slot1"));
  const auto pg_ts = test_cluster_.pg_ts_idx_;

  Client client{"slot1"};
  ASSERT_OK(StartClient(&client));
  ASSERT_OK(InsertRows(conn, "t1", 1, 10));
  ASSERT_OK(WaitForAllStreamed(conn, "t1", &client, kTimeout));
  ASSERT_OK(WaitForSlotMetrics(pg_ts, slot_stream_id, true /* published */));
  const auto metrics = SlotMetrics(pg_ts, slot_stream_id);

  const auto restart_time_at_start = ASSERT_RESULT(RestartTime(slot_stream_id));
  // Longer than the lag that is asserted on, so the lags would exceed it if they grew.
  const auto idle_time = kSmallLag * 2;
  const auto idle_end = MonoTime::Now() + idle_time;
  while (MonoTime::Now() < idle_end) {
    SleepFor(1s);
    if (MonoTime::Now() + idle_time / 2 < idle_end) {
      // The lags take a few seconds to settle after the stream starts.
      continue;
    }
    ASSERT_LT(metrics->cdcsdk_sent_lag_micros->value(), Micros(kSmallLag));
    ASSERT_TRUE(std::cmp_less(metrics->cdcsdk_flush_lag->value(), Micros(kSmallLag)));
  }
  const auto restart_time_when_idle = ASSERT_RESULT(RestartTime(slot_stream_id));
  ASSERT_GT(
      restart_time_when_idle.GetPhysicalValueMicros(),
      restart_time_at_start.GetPhysicalValueMicros() + Micros(idle_time - kSmallLag));
  // Never past the CDC safe time, below which every change is in the table.
  ASSERT_LE(
      restart_time_when_idle, ASSERT_RESULT(MasterCdcSafeTime(ASSERT_RESULT(DatabaseOid(conn)))));

  // Changes from after the idle time are streamed, by this walsender and by the next one, which
  // starts from where the idle slot was moved to.
  ASSERT_OK(InsertRows(conn, "t1", 11, 20));
  ASSERT_OK(WaitForAllStreamed(conn, "t1", &client, kTimeout));
  KillClient(&client, SIGINT);
  ASSERT_OK(InsertRows(conn, "t1", 21, 30));
  ASSERT_OK(StartClient(&client));
  ASSERT_OK(WaitForAllStreamed(conn, "t1", &client, kTimeout));
  KillClient(&client, SIGINT);
  ASSERT_NO_FATALS(VerifyExactlyOnce(conn, "t1", client.sessions));
}

// A slot without a walsender still has its metrics, from the tserver that last hosted one: its
// lags grow, which is what an alert on a slot nobody reads is set on, and its counters stay. A
// new walsender carries the counters on rather than start them at 0.
TEST_F(CDCSDKCdcTableMetricsTest, SlotMetricsWithoutWalsender) {
  auto conn = ASSERT_RESULT(SetUpStreamedTable());
  const auto slot_stream_id = ASSERT_RESULT(SlotStreamId("slot1"));
  const auto pg_ts = test_cluster_.pg_ts_idx_;

  Client client{"slot1"};
  ASSERT_OK(StartClient(&client));
  ASSERT_OK(InsertRows(conn, "t1", 1, 10));
  ASSERT_OK(WaitForAllStreamed(conn, "t1", &client, kTimeout));
  ASSERT_OK(WaitForSlotMetrics(pg_ts, slot_stream_id, true /* published */));
  KillClient(&client, SIGINT);
  ASSERT_OK(WaitForSlotInactive("slot1"));

  const auto metrics = SlotMetrics(pg_ts, slot_stream_id);
  const auto events_at_stop = metrics->cdcsdk_change_event_count->value();
  const auto traffic_at_stop = metrics->cdcsdk_traffic_sent->value();
  ASSERT_GT(events_at_stop, 0);
  ASSERT_GT(traffic_at_stop, 0);
  // The walsender's last report clears its pid.
  ASSERT_EQ(ASSERT_RESULT(SlotEntry(slot_stream_id)).active_pid, 0);

  // Writes that nobody reads.
  ASSERT_OK(InsertRows(conn, "t1", 11, 20));
  const auto wait = kSmallLag * 2;
  ASSERT_OK(LoggedWaitFor(
      [&] {
        return metrics->cdcsdk_sent_lag_micros->value() > Micros(wait) &&
               std::cmp_greater(metrics->cdcsdk_flush_lag->value(), Micros(wait));
      },
      kTimeout, "Wait for the lags of the slot without a walsender to grow"));
  ASSERT_EQ(SlotMetrics(pg_ts, slot_stream_id), metrics);
  ASSERT_EQ(metrics->cdcsdk_change_event_count->value(), events_at_stop);
  ASSERT_EQ(metrics->cdcsdk_traffic_sent->value(), traffic_at_stop);

  ASSERT_OK(StartClient(&client));
  ASSERT_OK(WaitForAllStreamed(conn, "t1", &client, kTimeout));
  ASSERT_OK(LoggedWaitFor(
      [&] {
        return metrics->cdcsdk_change_event_count->value() > events_at_stop &&
               metrics->cdcsdk_traffic_sent->value() > traffic_at_stop &&
               metrics->cdcsdk_sent_lag_micros->value() < Micros(kSmallLag) &&
               std::cmp_less(metrics->cdcsdk_flush_lag->value(), Micros(kSmallLag));
      },
      kTimeout, "Wait for the metrics of the slot to follow its new walsender"));
  KillClient(&client, SIGINT);
}

// The tserver that hosts the walsender restarts. It publishes the slot's metrics again from what
// is kept with the slot, before any walsender is back, and the counters go on from there.
TEST_F(CDCSDKCdcTableMetricsTest, SlotMetricsAcrossTserverRestart) {
  auto conn = ASSERT_RESULT(SetUpStreamedTable());
  const auto slot_stream_id = ASSERT_RESULT(SlotStreamId("slot1"));
  const auto pg_ts = test_cluster_.pg_ts_idx_;

  Client client{"slot1"};
  ASSERT_OK(StartClient(&client));
  ASSERT_OK(InsertRows(conn, "t1", 1, 50));
  ASSERT_OK(WaitForAllStreamed(conn, "t1", &client, kTimeout));
  ASSERT_OK(WaitForSlotMetrics(pg_ts, slot_stream_id, true /* published */));
  uint64_t events_before = 0;
  ASSERT_OK(LoggedWaitFor(
      [&]() -> Result<bool> {
        events_before =
            VERIFY_RESULT(SlotEntry(slot_stream_id)).slot_change_event_count.value_or(0);
        // The 50 rows are one transaction.
        return events_before >= 52;
      },
      kTimeout, "Wait for the totals of the slot to be kept"));
  const auto traffic_before = *ASSERT_RESULT(SlotEntry(slot_stream_id)).slot_traffic_sent;

  StopTserver(pg_ts);
  ASSERT_OK(StartTserver(pg_ts));
  // The walsender went with the tserver, and the client does not reconnect on its own.
  ASSERT_OK(WaitForSlotMetrics(pg_ts, slot_stream_id, true /* published */));
  {
    const auto metrics = SlotMetrics(pg_ts, slot_stream_id);
    ASSERT_GE(metrics->cdcsdk_change_event_count->value(), events_before);
    ASSERT_GE(metrics->cdcsdk_traffic_sent->value(), traffic_before);
  }

  conn = ASSERT_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
  ASSERT_OK(InsertRows(conn, "t1", 51, 100));
  ASSERT_OK(EnsureClientRunning(&client));
  ASSERT_OK(WaitForAllStreamed(conn, "t1", &client, 120s * kTimeMultiplier));
  ASSERT_OK(LoggedWaitFor(
      [&] {
        const auto metrics = SlotMetrics(pg_ts, slot_stream_id);
        return metrics && std::cmp_greater(metrics->cdcsdk_change_event_count->value(),
                                           events_before) &&
               metrics->cdcsdk_sent_lag_micros->value() < Micros(kSmallLag);
      },
      kTimeout, "Wait for the metrics of the slot to follow its new walsender"));
  KillClient(&client, SIGINT);
}

// The slot's metrics do not depend on the master: across its restart the walsender goes on
// streaming and reporting, and the tserver goes on publishing.
TEST_F(CDCSDKCdcTableMetricsTest, SlotMetricsAcrossMasterRestart) {
  auto conn = ASSERT_RESULT(SetUpStreamedTable());
  const auto slot_stream_id = ASSERT_RESULT(SlotStreamId("slot1"));
  const auto pg_ts = test_cluster_.pg_ts_idx_;

  Client client{"slot1"};
  ASSERT_OK(StartClient(&client));
  ASSERT_OK(InsertRows(conn, "t1", 1, 50));
  ASSERT_OK(WaitForAllStreamed(conn, "t1", &client, kTimeout));
  ASSERT_OK(WaitForSlotMetrics(pg_ts, slot_stream_id, true /* published */));
  const auto metrics = SlotMetrics(pg_ts, slot_stream_id);
  ASSERT_OK(LoggedWaitFor(
      [&] { return metrics->cdcsdk_change_event_count->value() >= 52; }, kTimeout,
      "Wait for the walsender to report what it sent"));
  const auto events_before = metrics->cdcsdk_change_event_count->value();

  ASSERT_OK(StopAndStartMaster(2s * kTimeMultiplier));
  conn = ASSERT_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
  ASSERT_OK(InsertRows(conn, "t1", 51, 100));
  ASSERT_OK(WaitForAllStreamed(conn, "t1", &client, 120s * kTimeMultiplier));

  ASSERT_OK(LoggedWaitFor(
      [&] {
        const auto current = SlotMetrics(pg_ts, slot_stream_id);
        return current && current->cdcsdk_change_event_count->value() >= events_before + 52 &&
               current->cdcsdk_sent_lag_micros->value() < Micros(kSmallLag) &&
               std::cmp_less(current->cdcsdk_flush_lag->value(), Micros(kSmallLag));
      },
      kTimeout, "Wait for the metrics of the slot after the master restart"));
  // The same walsender, if the stream survived the restart, and then exactly what it sent.
  if (client.sessions.size() == 1) {
    ASSERT_EQ(
        SlotMetrics(pg_ts, slot_stream_id)->cdcsdk_change_event_count->value(), events_before + 52);
  }
  KillClient(&client, SIGINT);
}

// A slot's walsender moves from one tserver to another. Only the tserver of the last report
// publishes the slot's metrics, and the counters carry over: they never go back, also when the
// old walsender reports once more after the new one.
TEST_F(CDCSDKCdcTableMetricsTest, SlotMetricsMoveWithWalsender) {
  auto conn = ASSERT_RESULT(SetUpStreamedTable());
  const auto slot_stream_id = ASSERT_RESULT(SlotStreamId("slot1"));
  constexpr size_t kOldTserver = 0;
  constexpr size_t kNewTserver = 1;
  const auto uuid_of = [&](size_t tserver_index) {
    return test_cluster()->mini_tablet_server(tserver_index)->server()->permanent_uuid();
  };

  // A walsender on the old tserver: its first report gets the totals of a slot that nothing was
  // sent for, and its later ones add what it sent.
  ASSERT_EQ(
      ASSERT_RESULT(ReportSlotStats(kOldTserver, slot_stream_id, ClusterNow())),
      (std::pair<uint64_t, uint64_t>{0, 0}));
  ASSERT_EQ(
      ASSERT_RESULT(
          ReportSlotStats(kOldTserver, slot_stream_id, ClusterNow(), std::pair{100, 5000})),
      (std::pair<uint64_t, uint64_t>{100, 5000}));
  ASSERT_OK(WaitForSlotMetrics(kOldTserver, slot_stream_id, true /* published */));
  {
    const auto metrics = SlotMetrics(kOldTserver, slot_stream_id);
    ASSERT_EQ(metrics->cdcsdk_change_event_count->value(), 100);
    ASSERT_EQ(metrics->cdcsdk_traffic_sent->value(), 5000);
    ASSERT_LT(metrics->cdcsdk_sent_lag_micros->value(), Micros(kSmallLag));
  }
  ASSERT_EQ(ASSERT_RESULT(SlotEntry(slot_stream_id)).slot_host_tserver, uuid_of(kOldTserver));
  ASSERT_EQ(SlotMetrics(kNewTserver, slot_stream_id), nullptr);

  // The walsender on the new tserver starts from the totals of the old one.
  const auto carried_over = ASSERT_RESULT(ReportSlotStats(kNewTserver, slot_stream_id, ClusterNow()));
  ASSERT_EQ(carried_over, (std::pair<uint64_t, uint64_t>{100, 5000}));
  ASSERT_EQ(
      ASSERT_RESULT(
          ReportSlotStats(kNewTserver, slot_stream_id, ClusterNow(), std::pair{150, 7000})),
      (std::pair<uint64_t, uint64_t>{150, 7000}));
  ASSERT_EQ(ASSERT_RESULT(SlotEntry(slot_stream_id)).slot_host_tserver, uuid_of(kNewTserver));
  ASSERT_OK(WaitForSlotMetrics(kNewTserver, slot_stream_id, true /* published */));
  // The old tserver sees at its next periodic update that the slot is hosted elsewhere.
  ASSERT_OK(WaitForSlotMetrics(kOldTserver, slot_stream_id, false /* published */));
  {
    const auto metrics = SlotMetrics(kNewTserver, slot_stream_id);
    ASSERT_EQ(metrics->cdcsdk_change_event_count->value(), 150);
    ASSERT_EQ(metrics->cdcsdk_traffic_sent->value(), 7000);
  }

  // A late report of the old walsender, as it exits, with the totals it had. The slot stays that
  // of the new one: its totals, and the tserver that publishes its metrics.
  ASSERT_EQ(
      ASSERT_RESULT(ReportSlotStats(
          kOldTserver, slot_stream_id, ClusterNow(), std::pair{100, 5000}, true /* exiting */)),
      (std::pair<uint64_t, uint64_t>{150, 7000}));
  ASSERT_EQ(ASSERT_RESULT(SlotEntry(slot_stream_id)).slot_host_tserver, uuid_of(kNewTserver));
  // The new walsender reports again.
  ASSERT_EQ(
      ASSERT_RESULT(
          ReportSlotStats(kNewTserver, slot_stream_id, ClusterNow(), std::pair{160, 7500})),
      (std::pair<uint64_t, uint64_t>{160, 7500}));
  ASSERT_OK(WaitForSlotMetrics(kOldTserver, slot_stream_id, false /* published */));
  ASSERT_OK(WaitForSlotMetrics(kNewTserver, slot_stream_id, true /* published */));
  ASSERT_OK(LoggedWaitFor(
      [&] {
        return SlotMetrics(kNewTserver, slot_stream_id)->cdcsdk_change_event_count->value() == 160;
      },
      kTimeout, "Wait for the totals of the new walsender"));

  // The slot is dropped: nobody publishes its metrics any more.
  ASSERT_OK(conn.Fetch("SELECT pg_drop_replication_slot('slot1')"));
  ASSERT_OK(WaitForSlotMetrics(kNewTserver, slot_stream_id, false /* published */));
  ASSERT_NOK(ReportSlotStats(kNewTserver, slot_stream_id, ClusterNow(), std::pair{170, 8000}));
}

// A report is only taken for a slot that streams from the CDC table.
TEST_F(CDCSDKCdcTableMetricsTest, SlotStatsReportOfOtherStreamsRefused) {
  auto conn = ASSERT_RESULT(SetUpStreamedTable());
  const auto internal_stream_id = ASSERT_RESULT(InternalStreamId());
  ASSERT_NOK(ReportSlotStats(0, internal_stream_id, ClusterNow()));
  ASSERT_NOK(ReportSlotStats(0, xrepl::StreamId::GenerateRandom(), ClusterNow()));
  // Nothing was kept or published for the internal stream.
  ASSERT_FALSE(ASSERT_RESULT(SlotEntry(internal_stream_id)).slot_host_tserver.has_value());
  ASSERT_EQ(SlotMetrics(0, internal_stream_id), nullptr);
}

}  // namespace yb::cdc
