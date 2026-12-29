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

// What the master leader shows of the CDC table: the lag and skew gauges of the CDC safe time of
// a database, and the /cdc-table page.

#include <functional>
#include <optional>
#include <sstream>
#include <string>

#include <rapidjson/document.h>

#include "yb/integration-tests/cdcsdk_cdc_table_slot_test_base.h"

#include "yb/master/cdcsdk_manager.h"
#include "yb/master/xcluster/xcluster_consumer_metrics.h"
#include "yb/master/xcluster/xcluster_manager.h"
#include "yb/master/xcluster/xcluster_safe_time_service.h"

#include "yb/util/curl_util.h"
#include "yb/util/faststring.h"
#include "yb/util/metrics.h"

namespace yb::cdc {

class CDCSDKCdcTableMasterObservabilityTest : public CDCSDKCdcTableSlotTest {
 public:
  // The lag stays below the first while the pollers of the database keep up, and a poller has to
  // be held back for longer than that to get it past the second.
  const uint64_t kHealthyLagMs = 15000 * kTimeMultiplier;
  const uint64_t kHeldBackLagMs = 2 * kHealthyLagMs;

  Result<master::XClusterSafeTimeService*> LeaderSafeTimeService() {
    return VERIFY_RESULT(LeaderCatalogManager())
        ->GetXClusterManagerImpl()
        ->TEST_xcluster_safe_time_service();
  }

  // The gauges of the CDC safe time of the database on the master leader, or nullopt if it
  // publishes none.
  Result<std::optional<xcluster::SafeTimeLagAndSkew>> CdcSafeTimeGauges(
      const NamespaceId& namespace_id) {
    auto* metrics = VERIFY_RESULT(LeaderCatalogManager())
                        ->GetCdcsdkManagerImpl()
                        .TEST_GetCdcSafeTimeMetrics(namespace_id);
    if (!metrics) {
      return std::nullopt;
    }
    return xcluster::SafeTimeLagAndSkew{
        .lag_ms = metrics->consumer_safe_time_lag->value(),
        .skew_ms = metrics->consumer_safe_time_skew->value()};
  }

  Status WaitForCdcSafeTimeGauges(
      const NamespaceId& namespace_id,
      const std::function<bool(const xcluster::SafeTimeLagAndSkew&)>& condition,
      const std::string& description) {
    return LoggedWaitFor(
        [&]() -> Result<bool> {
          const auto gauges = VERIFY_RESULT(CdcSafeTimeGauges(namespace_id));
          if (!gauges) {
            return false;
          }
          LOG(INFO) << "CDC safe time lag: " << gauges->lag_ms << " ms, skew: " << gauges->skew_ms
                    << " ms";
          return condition(*gauges);
        },
        kTimeout, description);
  }

  // The gauges are those of a safe time that keeps up. They are 0 while the database has no safe
  // time yet, which is not that.
  Status WaitForHealthyCdcSafeTimeGauges(const NamespaceId& namespace_id) {
    return WaitForCdcSafeTimeGauges(
        namespace_id,
        [this](const auto& gauges) {
          return gauges.lag_ms > 0 && gauges.lag_ms < kHealthyLagMs &&
                 gauges.skew_ms < kHealthyLagMs;
        },
        "Wait for the CDC safe time gauges of a database whose pollers keep up");
  }

  // The number of tservers that have a CDC table poller. Each reports the lowest safe time of
  // its pollers of a stream, so the skew shows a poller that is behind only if another tserver
  // has pollers of the stream too.
  size_t NumTserversWithPollers() {
    size_t result = 0;
    for (size_t i = 0; i < test_cluster()->num_tablet_servers(); ++i) {
      auto* consumer = test_cluster()->mini_tablet_server(i)->server()->GetXClusterConsumer();
      if (consumer && !consumer->TEST_ListPollers().empty()) {
        ++result;
      }
    }
    return result;
  }

  // What the master leader serves at the path.
  Result<std::string> FetchFromLeaderMaster(const std::string& path) {
    const auto address = VERIFY_RESULT(test_cluster()->GetLeaderMiniMaster())->bound_http_addr();
    faststring content;
    RETURN_NOT_OK(EasyCurl().FetchURL(Format("http://$0$1", address, path), &content));
    return content.ToString();
  }

  Status FetchCdcTableJson(rapidjson::Document* doc) {
    const auto content = VERIFY_RESULT(FetchFromLeaderMaster("/api/v1/cdc-table"));
    SCHECK(
        !doc->Parse(content.c_str(), content.size()).HasParseError() && doc->IsObject() &&
            doc->HasMember("enabled"),
        IllegalState, Format("Unexpected response of /api/v1/cdc-table: $0", content));
    return Status::OK();
  }

  // The entry of the database in a response of /api/v1/cdc-table, or nullptr if it has none.
  static const rapidjson::Value* FindDatabase(
      const rapidjson::Document& doc, const NamespaceId& namespace_id) {
    const auto databases = doc.FindMember("databases");
    if (databases == doc.MemberEnd()) {
      return nullptr;
    }
    for (const auto& database : databases->value.GetArray()) {
      if (database["namespace_id"].GetString() == namespace_id) {
        return &database;
      }
    }
    return nullptr;
  }

  static std::string StringMember(const rapidjson::Value& value, const char* name) {
    return value[name].GetString();
  }
};

// The gauges of a database with a slot follow its CDC safe time: the lag is small while its
// pollers keep up with the writes, grows for as long as one of them is held back, along with the
// skew to the tservers whose pollers all go on, and comes back down once that poller has caught
// up.
TEST_F(CDCSDKCdcTableMasterObservabilityTest, SafeTimeGaugesFollowPollers) {
  auto conn = ASSERT_RESULT(SetUpPublishedTable());
  const auto namespace_id = GetPgsqlNamespaceId(ASSERT_RESULT(DatabaseOid(conn)));
  const auto tablet_ids = ASSERT_RESULT(TabletIds("t1"));
  ASSERT_EQ(tablet_ids.size(), 3);

  TestThreadHolder thread_holder;
  StartInserts(&thread_holder, "t1");
  ASSERT_OK(WaitForChanges(conn, 100));
  ASSERT_OK(WaitForHealthyCdcSafeTimeGauges(namespace_id));
  const auto deadline = CoarseMonoClock::Now() + 5s * kTimeMultiplier;
  while (CoarseMonoClock::Now() < deadline) {
    const auto gauges = ASSERT_RESULT(CdcSafeTimeGauges(namespace_id));
    ASSERT_TRUE(gauges.has_value());
    ASSERT_LT(gauges->lag_ms, kHeldBackLagMs);
    ASSERT_LT(gauges->skew_ms, kHeldBackLagMs);
    SleepFor(500ms);
  }

  PausePollerOf(tablet_ids[0]);
  const bool expect_skew = NumTserversWithPollers() > 1;
  LOG(INFO) << "Expecting a skew: " << expect_skew;
  ASSERT_OK(WaitForCdcSafeTimeGauges(
      namespace_id,
      [this, expect_skew](const auto& gauges) {
        return gauges.lag_ms >= kHeldBackLagMs &&
               (!expect_skew || gauges.skew_ms >= kHealthyLagMs);
      },
      "Wait for the CDC safe time gauges to show the tablet that is not polled"));

  ResumePollers();
  ASSERT_OK(WaitForHealthyCdcSafeTimeGauges(namespace_id));
  thread_holder.Stop();
}

// A database that only has a CDC table is not an xCluster target, and must not show up as one
// under xCluster's gauges, which are alerted on as xCluster replication lag.
TEST_F(CDCSDKCdcTableMasterObservabilityTest, NoXClusterGaugesForCdcOnlyDatabase) {
  auto conn = ASSERT_RESULT(SetUpPublishedTable());
  const auto namespace_id = GetPgsqlNamespaceId(ASSERT_RESULT(DatabaseOid(conn)));
  ASSERT_OK(WaitForHealthyCdcSafeTimeGauges(namespace_id));

  auto* service = ASSERT_RESULT(LeaderSafeTimeService());
  auto* cdc_metrics = ASSERT_RESULT(LeaderCatalogManager())
                          ->GetCdcsdkManagerImpl()
                          .TEST_GetCdcSafeTimeMetrics(namespace_id);
  ASSERT_NE(cdc_metrics, nullptr);
  const auto cdc_entity_id = Format("cdc_table:$0", namespace_id);
  ASSERT_EQ(cdc_metrics->entity()->id(), cdc_entity_id);
  ASSERT_EQ(service->TEST_GetMetricsForNamespace(namespace_id), nullptr);

  // The same as the master exports it.
  const auto namespace_label = Format("namespace_id=\"$0\"", namespace_id);
  const auto entity_label = Format("metric_id=\"$0\"", cdc_entity_id);
  bool has_lag = false;
  bool has_skew = false;
  std::istringstream metrics(ASSERT_RESULT(FetchFromLeaderMaster("/prometheus-metrics")));
  for (std::string line; std::getline(metrics, line);) {
    ASSERT_FALSE(line.starts_with("consumer_safe_time_")) << line;
    if (!line.contains(namespace_label) || !line.contains(entity_label)) {
      continue;
    }
    has_lag |= line.starts_with("cdc_consumer_safe_time_lag{");
    has_skew |= line.starts_with("cdc_consumer_safe_time_skew{");
  }
  ASSERT_TRUE(has_lag);
  ASSERT_TRUE(has_skew);

  // The lookup of the xCluster gauges above left nothing behind for the updates since to trip
  // over.
  SleepFor(3s * kTimeMultiplier);
  ASSERT_OK(WaitForHealthyCdcSafeTimeGauges(namespace_id));
  ASSERT_EQ(
      ASSERT_RESULT(LeaderSafeTimeService())->TEST_GetMetricsForNamespace(namespace_id), nullptr);
}

// A master that restarts has none of the gauges it had. It publishes them again once it knows
// which tablets are polled.
TEST_F(CDCSDKCdcTableMasterObservabilityTest, SafeTimeGaugesAcrossMasterRestart) {
  auto conn = ASSERT_RESULT(SetUpPublishedTable());
  const auto namespace_id = GetPgsqlNamespaceId(ASSERT_RESULT(DatabaseOid(conn)));
  ASSERT_OK(conn.Execute("INSERT INTO t1 SELECT i, 'a' FROM generate_series(1, 10) i"));
  ASSERT_OK(WaitForHealthyCdcSafeTimeGauges(namespace_id));

  ASSERT_OK(test_cluster()->mini_master()->Restart());
  ASSERT_OK(test_cluster()->WaitForAllTabletServers());

  ASSERT_OK(conn.Execute("INSERT INTO t1 SELECT i, 'a' FROM generate_series(11, 20) i"));
  ASSERT_OK(WaitForChanges(conn, 20));
  ASSERT_OK(WaitForHealthyCdcSafeTimeGauges(namespace_id));
  ASSERT_EQ(
      ASSERT_RESULT(LeaderSafeTimeService())->TEST_GetMetricsForNamespace(namespace_id), nullptr);
}

// Only the master leader computes the CDC safe time, so a new leader is the one that publishes
// the gauges from then on.
TEST_F(CDCSDKCdcTableMasterObservabilityTest, SafeTimeGaugesAcrossMasterLeaderChange) {
  ASSERT_OK(SetUpCluster(3 /* num_masters */));
  auto conn = ASSERT_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
  ASSERT_OK(CreateTestTable(conn, "t1"));
  ASSERT_OK(conn.Execute("CREATE PUBLICATION pub FOR TABLE t1"));
  ASSERT_RESULT(CreateSlot());
  const auto namespace_id = GetPgsqlNamespaceId(ASSERT_RESULT(DatabaseOid(conn)));
  ASSERT_OK(conn.Execute("INSERT INTO t1 SELECT i, 'a' FROM generate_series(1, 10) i"));
  ASSERT_OK(WaitForHealthyCdcSafeTimeGauges(namespace_id));

  const auto old_leader = test_cluster()->LeaderMasterIdx();
  ASSERT_OK(test_cluster()->StepDownMasterLeaderAndWaitForNewLeader());
  LOG(INFO) << "Master " << test_cluster()->LeaderMasterIdx() << " leads";
  ASSERT_NE(test_cluster()->LeaderMasterIdx(), old_leader);

  ASSERT_OK(conn.Execute("INSERT INTO t1 SELECT i, 'a' FROM generate_series(11, 20) i"));
  ASSERT_OK(WaitForChanges(conn, 20));
  ASSERT_OK(WaitForHealthyCdcSafeTimeGauges(namespace_id));
  ASSERT_EQ(
      ASSERT_RESULT(LeaderSafeTimeService())->TEST_GetMetricsForNamespace(namespace_id), nullptr);
}

// The /cdc-table page of the master leader and its JSON form have, for a database with a slot,
// what the master has it polled by: its internal stream and CDC table, the registry, the slot, the
// polled table and the safe times.
TEST_F(CDCSDKCdcTableMasterObservabilityTest, CdcTablePage) {
  ASSERT_OK(SetUpCluster());
  auto conn = ASSERT_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
  ASSERT_OK(CreateTestTable(conn, "t1"));
  ASSERT_OK(conn.Execute("CREATE PUBLICATION pub FOR TABLE t1"));
  const auto database_oid = ASSERT_RESULT(DatabaseOid(conn));
  const auto namespace_id = GetPgsqlNamespaceId(database_oid);

  // Without a replication slot no database is polled.
  auto page = ASSERT_RESULT(FetchFromLeaderMaster("/cdc-table"));
  ASSERT_STR_CONTAINS(page, "No database is polled into a CDC table");
  rapidjson::Document doc;
  ASSERT_OK(FetchCdcTableJson(&doc));
  ASSERT_TRUE(doc["enabled"].GetBool());
  ASSERT_EQ(FindDatabase(doc, namespace_id), nullptr);

  const auto slot_id = ASSERT_RESULT(CreateSlot());
  ASSERT_RESULT(WaitForCdcSafeTime(test_cluster_.pg_ts_idx_, database_oid, Now()));
  const auto safe_time_before = ASSERT_RESULT(MasterCdcSafeTime(database_oid));
  ASSERT_TRUE(safe_time_before.is_valid());

  auto* catalog_manager = ASSERT_RESULT(LeaderCatalogManager());
  CdcTablePollerRegistryPB registry;
  const rapidjson::Value* database = nullptr;
  ASSERT_OK(LoggedWaitFor(
      [&]() -> Result<bool> {
        registry = VERIFY_RESULT(catalog_manager->GetCdcsdkManagerImpl().GetCdcTableRegistry());
        RETURN_NOT_OK(FetchCdcTableJson(&doc));
        database = FindDatabase(doc, namespace_id);
        // The registry can change between the two reads, and the master has no catalog safe time
        // before it has served the poller of the sys catalog tablet.
        return doc["registry_version"].GetUint64() == registry.version() && database &&
               (*database)["cdc_safe_time"].IsObject() &&
               (*database)["catalog_safe_time"].IsObject();
      },
      kTimeout, "Wait for /api/v1/cdc-table to have the safe times of the database"));
  LOG(INFO) << "CDC table poller registry: " << registry.ShortDebugString();

  ASSERT_TRUE(doc["registry_computed"].GetBool());
  ASSERT_GT(registry.version(), 0);

  const auto internal_stream_id = ASSERT_RESULT(InternalStream())->id();
  std::string sys_catalog_poller_ts_uuid;
  for (const auto& stream : registry.streams()) {
    if (stream.stream_id() == internal_stream_id) {
      sys_catalog_poller_ts_uuid = stream.sys_catalog_poller_ts_uuid();
    }
  }
  ASSERT_FALSE(sys_catalog_poller_ts_uuid.empty());
  ASSERT_EQ(StringMember(*database, "sys_catalog_poller_ts_uuid"), sys_catalog_poller_ts_uuid);
  const auto cdc_table = catalog_manager->GetTableInfoFromNamespaceNameAndTableName(
      YQL_DATABASE_PGSQL, test_namespace_name, master::kPgYbCdcChangesTableName, "public");
  ASSERT_TRUE(cdc_table != nullptr);
  const auto t1_id =
      ASSERT_RESULT(GetTable(&test_cluster_, test_namespace_name, "t1")).table_id();
  ASSERT_EQ(StringMember(*database, "namespace_name"), test_namespace_name);
  ASSERT_EQ(StringMember(*database, "stream_id"), internal_stream_id);
  ASSERT_TRUE((*database)["in_registry"].GetBool());
  ASSERT_EQ(StringMember(*database, "cdc_table_id"), cdc_table->id());
  ASSERT_EQ((*database)["num_polled_tablets"].GetUint64(), 3);
  ASSERT_TRUE((*database)["poll_sys_catalog"].GetBool());

  const auto& slots = (*database)["slots"];
  ASSERT_EQ(slots.Size(), 1);
  const auto& slot = slots[rapidjson::SizeType(0)];
  ASSERT_EQ(StringMember(slot, "slot_id"), slot_id.ToString());
  ASSERT_EQ(StringMember(slot, "slot_name"), "test_slot_1");
  ASSERT_EQ(StringMember(slot, "publication_name"), "pub");
  ASSERT_FALSE(slot["takes_new_tables"].GetBool());

  const auto& polled_tables = (*database)["polled_tables"];
  ASSERT_EQ(polled_tables.Size(), 1);
  const auto& polled_table = polled_tables[rapidjson::SizeType(0)];
  ASSERT_EQ(StringMember(polled_table, "table_id"), t1_id);
  ASSERT_EQ(StringMember(polled_table, "table_name"), "t1");
  ASSERT_EQ(polled_table["num_tablets"].GetUint64(), 3);
  // The table is in the scope of the slot.
  ASSERT_TRUE(polled_table["stop_time"].IsNull());

  const auto& cdc_safe_time = (*database)["cdc_safe_time"];
  ASSERT_GE(cdc_safe_time["hybrid_time"].GetUint64(), safe_time_before.ToUint64());
  ASSERT_FALSE(StringMember(cdc_safe_time, "time").empty());
  ASSERT_LT(cdc_safe_time["lag_ms"].GetUint64(), kHeldBackLagMs);
  const auto& catalog_safe_time = (*database)["catalog_safe_time"];
  ASSERT_GT(catalog_safe_time["hybrid_time"].GetUint64(), 0);
  ASSERT_FALSE(StringMember(catalog_safe_time, "time").empty());
  ASSERT_LT(catalog_safe_time["lag_ms"].GetUint64(), kHeldBackLagMs);

  page = ASSERT_RESULT(FetchFromLeaderMaster("/cdc-table"));
  ASSERT_STR_CONTAINS(page, "CDC table state");
  ASSERT_STR_CONTAINS(page, "registry_version: ");
  ASSERT_STR_CONTAINS(page, "sys_catalog_poller_ts_uuid: " + sys_catalog_poller_ts_uuid);
  ASSERT_STR_CONTAINS(page, "Database: " + test_namespace_name);
  ASSERT_STR_CONTAINS(page, "NamespaceId: " + namespace_id);
  ASSERT_STR_CONTAINS(page, "internal_stream_id: " + internal_stream_id);
  ASSERT_STR_CONTAINS(page, "cdc_table_id: " + cdc_table->id());
  ASSERT_STR_CONTAINS(page, "polled_tablets: 3 and the sys catalog tablet");
  ASSERT_STR_CONTAINS(page, "test_slot_1");
  ASSERT_STR_CONTAINS(page, slot_id.ToString());
  ASSERT_STR_CONTAINS(page, t1_id);
  ASSERT_STR_CONTAINS(page, "cdc_safe_time: ");
  ASSERT_STR_NOT_CONTAINS(page, "cdc_safe_time: none");
  ASSERT_STR_NOT_CONTAINS(page, "catalog_safe_time: none");
}

}  // namespace yb::cdc
