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

#include <mutex>
#include <set>

#include "yb/common/hybrid_time.h"

#include "yb/gutil/walltime.h"

#include "yb/master/master_replication.pb.h"
#include "yb/master/xcluster/xcluster_consumer_metrics.h"
#include "yb/master/xcluster/xcluster_safe_time_service.h"

#include "yb/util/format.h"
#include "yb/util/metrics.h"
#include "yb/util/status_log.h"
#include "yb/util/test_util.h"

using std::string;

DECLARE_bool(xcluster_safe_time_table_include_stream_id);

namespace yb::xcluster {
inline std::ostream& operator<<(std::ostream& os, const SafeTimeTablePK& object) {
  return os << object.ToString();
}
}  // namespace yb::xcluster

namespace yb {
namespace master {

using OK = Status::OK;
using SafeTimeTablePK = xcluster::SafeTimeTablePK;


class XClusterSafeTimeServiceMocked : public XClusterSafeTimeService {
 public:
  XClusterSafeTimeServiceMocked()
      : XClusterSafeTimeService(nullptr, nullptr, nullptr), create_table_if_not_found_(false) {
    std::lock_guard lock(mutex_);
    safe_time_table_ready_ = true;
  }

  ~XClusterSafeTimeServiceMocked() {}

  Result<std::map<SafeTimeTablePK, HybridTime>> GetSafeTimeFromTable() override
      REQUIRES(mutex_) {
    create_table_if_not_found_ = VERIFY_RESULT(CreateTableRequired());

    return table_entries_;
  }

  Status RefreshProducerTabletToNamespaceMap() REQUIRES(mutex_) override {
    if (producer_tablet_namespace_map_ != consumer_registry_) {
      producer_tablet_namespace_map_ = consumer_registry_;
    }

    return OK();
  }

  XClusterNamespaceToSafeTimeMap GetXClusterNamespaceToSafeTimeMap() const override {
    return safe_time_map_;
  }

  Status SetXClusterSafeTime(
      const int64_t leader_term,
      const XClusterNamespaceToSafeTimeMap& new_safe_time_map_pb) override {
    safe_time_map_ = new_safe_time_map_pb;
    return OK();
  }

  Status CleanupEntriesFromTable(const std::vector<SafeTimeTablePK>& entries_to_delete) override
      REQUIRES(mutex_) {
    entries_to_delete_ = entries_to_delete;
    for (auto& entry : entries_to_delete_) {
      table_entries_.erase(entry);
    }
    return OK();
  }

  Result<HybridTime> GetLeaderSafeTimeFromCatalogManager() override { return leader_safe_time_; }

  void SetDdlQueueTablets(const std::vector<SafeTimeTablePK>& tablet_infos) {
    std::lock_guard lock(mutex_);
    ddl_queue_tablet_ids_.clear();
    for (const auto& tablet_info : tablet_infos) {
      ddl_queue_tablet_ids_.insert(tablet_info.tablet_id());
    }
  }

  // What the namespaces of consumer_registry_ are published as, which the service takes from the
  // registries that RefreshProducerTabletToNamespaceMap reads, and where their gauges go.
  void SetUpMetrics(
      MetricRegistry* metric_registry, const std::set<NamespaceId>& xcluster_namespace_ids,
      const std::set<NamespaceId>& cdc_table_namespace_ids) {
    std::lock_guard lock(mutex_);
    metric_registry_ = metric_registry;
    xcluster_namespace_ids_ = xcluster_namespace_ids;
    cdc_table_namespace_ids_ = cdc_table_namespace_ids;
  }

  std::map<SafeTimeTablePK, HybridTime> table_entries_;
  std::map<SafeTimeTablePK, NamespaceId> consumer_registry_;
  XClusterNamespaceToSafeTimeMap safe_time_map_;
  std::vector<SafeTimeTablePK> entries_to_delete_;
  HybridTime leader_safe_time_;
  bool create_table_if_not_found_;
};

class XClusterSafeTimeServiceTest : public YBTest {
 public:
  const xcluster::ReplicationGroupId replication_group_id = xcluster::ReplicationGroupId("c1");
  const NamespaceId db1 = "db1";
  const NamespaceId db2 = "db2";
  const xrepl::StreamId stream_id = xrepl::StreamId::GenerateRandom();
  const SafeTimeTablePK t1 = ConstructSafeTimeTablePK(replication_group_id, "t1", stream_id);
  const SafeTimeTablePK t2 = ConstructSafeTimeTablePK(replication_group_id, "t2", stream_id);
  const SafeTimeTablePK t3 = ConstructSafeTimeTablePK(replication_group_id, "t3", stream_id);
  const SafeTimeTablePK t4 = ConstructSafeTimeTablePK(replication_group_id, "t4", stream_id);
  const HybridTime ht1 = HybridTime(HybridTime::kInitial.ToUint64() + 1);
  const HybridTime ht2 = HybridTime(ht1.ToUint64() + 1);
  const HybridTime ht3 = HybridTime(ht2.ToUint64() + 1);
  const HybridTime ht_invalid = HybridTime::kInvalid;
  int64_t dummy_leader_term = 1;

  std::map<SafeTimeTablePK, NamespaceId> default_consumer_registry;

  XClusterSafeTimeServiceTest() {
    default_consumer_registry[t1] = db1;
    default_consumer_registry[t2] = db2;
    default_consumer_registry[t3] = db2;
  }

  SafeTimeTablePK ConstructSafeTimeTablePK(
      const xcluster::ReplicationGroupId& replication_group_id,
      const std::string& producer_tablet_id, const xrepl::StreamId& stream_id) {
    return CHECK_RESULT(SafeTimeTablePK::FromProducerTabletInfo(
        replication_group_id, producer_tablet_id, "not_a_sequences_data_alias", stream_id));
  }

  Result<bool> ComputeSafeTime(XClusterSafeTimeServiceMocked& safe_time_service) {
    return safe_time_service.ComputeSafeTime(dummy_leader_term);
  }

  Result<HybridTime> GetXClusterSafeTimeWithNoFilter(
      XClusterSafeTimeServiceMocked& safe_time_service, const NamespaceId& namespace_id) {
    return safe_time_service.GetXClusterSafeTimeForNamespace(
        namespace_id, XClusterSafeTimeFilter::NONE);
  }

  Result<HybridTime> GetXClusterSafeTimeFilterOutDdlQueue(
      XClusterSafeTimeServiceMocked& safe_time_service, const NamespaceId& namespace_id) {
    return safe_time_service.GetXClusterSafeTimeForNamespace(
        namespace_id, XClusterSafeTimeFilter::DDL_QUEUE);
  }
};

TEST_F(XClusterSafeTimeServiceTest, ComputeSafeTime) {
  // Empty config
  {
    XClusterSafeTimeServiceMocked safe_time_service;

    // Empty consumer registry
    ASSERT_OK(ComputeSafeTime(safe_time_service));
    ASSERT_EQ(safe_time_service.safe_time_map_.size(), 0);
    ASSERT_EQ(safe_time_service.entries_to_delete_.size(), 0);
    ASSERT_FALSE(safe_time_service.create_table_if_not_found_);

    // No table data
    safe_time_service.consumer_registry_ = default_consumer_registry;
    ASSERT_OK(ComputeSafeTime(safe_time_service));
    ASSERT_EQ(safe_time_service.safe_time_map_.size(), 2);
    ASSERT_EQ(safe_time_service.safe_time_map_[db1], ht_invalid);
    ASSERT_EQ(safe_time_service.safe_time_map_[db2], ht_invalid);
    ASSERT_EQ(safe_time_service.entries_to_delete_.size(), 0);
    ASSERT_TRUE(safe_time_service.create_table_if_not_found_);
  }

  // All tablets caught up
  {
    XClusterSafeTimeServiceMocked safe_time_service;
    safe_time_service.consumer_registry_ = default_consumer_registry;

    safe_time_service.table_entries_[t1] = ht1;
    safe_time_service.table_entries_[t2] = ht1;
    safe_time_service.table_entries_[t3] = ht1;

    ASSERT_OK(ComputeSafeTime(safe_time_service));
    ASSERT_EQ(safe_time_service.safe_time_map_.size(), 2);
    ASSERT_EQ(safe_time_service.safe_time_map_[db1], ht1);
    ASSERT_EQ(safe_time_service.safe_time_map_[db2], ht1);
    ASSERT_EQ(safe_time_service.entries_to_delete_.size(), 0);
  }

  // Missing tablet in db2
  {
    XClusterSafeTimeServiceMocked safe_time_service;
    safe_time_service.consumer_registry_ = default_consumer_registry;

    safe_time_service.table_entries_[t1] = ht2;
    safe_time_service.table_entries_[t2] = ht2;

    ASSERT_OK(ComputeSafeTime(safe_time_service));
    ASSERT_EQ(safe_time_service.safe_time_map_.size(), 2);
    ASSERT_EQ(safe_time_service.safe_time_map_[db1], ht2);
    ASSERT_EQ(safe_time_service.safe_time_map_[db2], ht_invalid);
    ASSERT_EQ(safe_time_service.entries_to_delete_.size(), 0);

    // Catchup the tablet
    safe_time_service.table_entries_[t3] = ht2;
    ASSERT_OK(ComputeSafeTime(safe_time_service));
    ASSERT_EQ(safe_time_service.safe_time_map_[db2], ht2);

    // Tablet going backwards due to stale YCQL write
    safe_time_service.table_entries_[t3] = ht1;
    ASSERT_OK(ComputeSafeTime(safe_time_service));
    ASSERT_EQ(safe_time_service.safe_time_map_[db1], ht2);
    ASSERT_EQ(safe_time_service.safe_time_map_[db2], ht2);
    ASSERT_EQ(safe_time_service.entries_to_delete_.size(), 0);
  }

  // Lagging tablet in db2
  {
    XClusterSafeTimeServiceMocked safe_time_service;
    safe_time_service.consumer_registry_ = default_consumer_registry;

    safe_time_service.table_entries_[t1] = ht2;
    safe_time_service.table_entries_[t2] = ht2;
    safe_time_service.table_entries_[t3] = ht1;

    ASSERT_OK(ComputeSafeTime(safe_time_service));
    ASSERT_EQ(safe_time_service.safe_time_map_.size(), 2);
    ASSERT_EQ(safe_time_service.safe_time_map_[db1], ht2);
    ASSERT_EQ(safe_time_service.safe_time_map_[db2], ht1);
    ASSERT_EQ(safe_time_service.entries_to_delete_.size(), 0);
  }

  // Extra tablet in db2
  {
    XClusterSafeTimeServiceMocked safe_time_service;
    safe_time_service.consumer_registry_ = default_consumer_registry;

    safe_time_service.table_entries_[t1] = ht2;
    safe_time_service.table_entries_[t2] = ht2;
    safe_time_service.table_entries_[t3] = ht2;
    safe_time_service.table_entries_[t4] = ht3;

    ASSERT_OK(ComputeSafeTime(safe_time_service));
    ASSERT_EQ(safe_time_service.safe_time_map_.size(), 2);
    ASSERT_EQ(safe_time_service.safe_time_map_[db1], ht2);
    ASSERT_EQ(safe_time_service.safe_time_map_[db2], ht2);
    ASSERT_EQ(safe_time_service.entries_to_delete_.size(), 1);
    ASSERT_EQ(safe_time_service.entries_to_delete_[0], t4);
  }

  // Stop replication
  {
    XClusterSafeTimeServiceMocked safe_time_service;
    safe_time_service.consumer_registry_ = default_consumer_registry;

    safe_time_service.table_entries_[t1] = ht1;
    safe_time_service.table_entries_[t2] = ht1;
    safe_time_service.table_entries_[t3] = ht1;

    auto further_computation_needed = ASSERT_RESULT(ComputeSafeTime(safe_time_service));
    ASSERT_TRUE(further_computation_needed);

    // Clear consumer registry
    safe_time_service.consumer_registry_.clear();
    further_computation_needed = ASSERT_RESULT(ComputeSafeTime(safe_time_service));
    ASSERT_FALSE(safe_time_service.create_table_if_not_found_);
    ASSERT_EQ(safe_time_service.entries_to_delete_.size(), 3);
    ASSERT_FALSE(further_computation_needed);

    // Reenable replication
    safe_time_service.consumer_registry_ = default_consumer_registry;
    further_computation_needed = ASSERT_RESULT(ComputeSafeTime(safe_time_service));
    ASSERT_TRUE(safe_time_service.create_table_if_not_found_);
    ASSERT_TRUE(further_computation_needed);
  }

  {
    XClusterSafeTimeServiceMocked safe_time_service;
    safe_time_service.consumer_registry_ = default_consumer_registry;

    const SafeTimeTablePK t5 = ConstructSafeTimeTablePK(replication_group_id, "t5", stream_id);
    safe_time_service.table_entries_[t1] = ht2;
    safe_time_service.table_entries_[t2] = ht2;
    safe_time_service.table_entries_[t3] = ht2;
    safe_time_service.table_entries_[t5] = ht1;
    safe_time_service.consumer_registry_[t5] = kSystemNamespaceId;

    auto result = ComputeSafeTime(safe_time_service);
    ASSERT_NOK(result);
    ASSERT_STR_CONTAINS(result.ToString(), "System tables cannot be replicated");
  }
}

TEST_F(XClusterSafeTimeServiceTest, ComputeSafeTimeWithFilters) {
  XClusterSafeTimeServiceMocked safe_time_service;
  safe_time_service.consumer_registry_ = default_consumer_registry;
  safe_time_service.leader_safe_time_ = ht2;

  const SafeTimeTablePK t5 = ConstructSafeTimeTablePK(replication_group_id, "t5", stream_id);
  safe_time_service.consumer_registry_[t4] = db1;
  safe_time_service.consumer_registry_[t5] = db1;

  // Define t1 and t2 as ddl_queue tablets.
  safe_time_service.SetDdlQueueTablets({t1, t2});

  // db1
  safe_time_service.table_entries_[t1] = ht1;  // ddl_queue
  safe_time_service.table_entries_[t4] = ht2;
  safe_time_service.table_entries_[t5] = ht3;
  // db2
  safe_time_service.table_entries_[t2] = ht2;  // ddl_queue
  safe_time_service.table_entries_[t3] = ht_invalid;

  ASSERT_OK(ComputeSafeTime(safe_time_service));
  ASSERT_EQ(safe_time_service.safe_time_map_.size(), 2);
  ASSERT_EQ(safe_time_service.safe_time_map_[db1], ht1);
  ASSERT_EQ(safe_time_service.safe_time_map_[db2], ht_invalid);
  ASSERT_EQ(safe_time_service.entries_to_delete_.size(), 0);

  auto db1_none = ASSERT_RESULT(GetXClusterSafeTimeWithNoFilter(safe_time_service, db1));
  auto db1_ddlqueue = ASSERT_RESULT(GetXClusterSafeTimeFilterOutDdlQueue(safe_time_service, db1));
  auto db2_none = ASSERT_RESULT(GetXClusterSafeTimeWithNoFilter(safe_time_service, db2));
  auto db2_ddlqueue = ASSERT_RESULT(GetXClusterSafeTimeFilterOutDdlQueue(safe_time_service, db2));
  ASSERT_EQ(db1_none, ht1);
  ASSERT_EQ(db1_ddlqueue, ht2);
  ASSERT_EQ(db2_none, ht_invalid);
  ASSERT_EQ(db2_ddlqueue, ht_invalid);

  // Update safe times and ensure safe time advances.
  safe_time_service.table_entries_[t1] = ht3;  // ddl_queue
  safe_time_service.table_entries_[t3] = ht3;

  ASSERT_OK(ComputeSafeTime(safe_time_service));
  ASSERT_EQ(safe_time_service.safe_time_map_.size(), 2);
  ASSERT_EQ(safe_time_service.safe_time_map_[db1], ht2);
  ASSERT_EQ(safe_time_service.safe_time_map_[db2], ht2);

  db1_none = ASSERT_RESULT(GetXClusterSafeTimeWithNoFilter(safe_time_service, db1));
  db1_ddlqueue = ASSERT_RESULT(GetXClusterSafeTimeFilterOutDdlQueue(safe_time_service, db1));
  db2_none = ASSERT_RESULT(GetXClusterSafeTimeWithNoFilter(safe_time_service, db2));
  db2_ddlqueue = ASSERT_RESULT(GetXClusterSafeTimeFilterOutDdlQueue(safe_time_service, db2));
  ASSERT_EQ(db1_none, ht2);
  ASSERT_EQ(db1_ddlqueue, ht2);
  ASSERT_EQ(db2_none, ht2);
  ASSERT_EQ(db2_ddlqueue, ht3);

  // Rollback safe times, ensure that computed safe time doesn't go backwards.
  safe_time_service.table_entries_[t1] = ht1;  // ddl_queue
  safe_time_service.table_entries_[t3] = ht1;

  ASSERT_OK(ComputeSafeTime(safe_time_service));
  ASSERT_EQ(safe_time_service.safe_time_map_.size(), 2);
  ASSERT_EQ(safe_time_service.safe_time_map_[db1], ht2);
  ASSERT_EQ(safe_time_service.safe_time_map_[db2], ht2);

  db1_none = ASSERT_RESULT(GetXClusterSafeTimeWithNoFilter(safe_time_service, db1));
  db1_ddlqueue = ASSERT_RESULT(GetXClusterSafeTimeFilterOutDdlQueue(safe_time_service, db1));
  db2_none = ASSERT_RESULT(GetXClusterSafeTimeWithNoFilter(safe_time_service, db2));
  db2_ddlqueue = ASSERT_RESULT(GetXClusterSafeTimeFilterOutDdlQueue(safe_time_service, db2));
  ASSERT_EQ(db1_none, ht2);
  ASSERT_EQ(db1_ddlqueue, ht2);
  ASSERT_EQ(db2_none, ht2);
  ASSERT_EQ(db2_ddlqueue, ht3);
}

TEST_F(XClusterSafeTimeServiceTest, ComputeSafeTimeWithFiltersSingleTablet) {
  XClusterSafeTimeServiceMocked safe_time_service;
  safe_time_service.leader_safe_time_ = ht2;

  // Only start with one tablet, and mark is as a ddl_queue tablet
  safe_time_service.consumer_registry_[t1] = db1;
  safe_time_service.SetDdlQueueTablets({t1});

  safe_time_service.table_entries_[t1] = ht1;

  ASSERT_OK(ComputeSafeTime(safe_time_service));
  ASSERT_EQ(safe_time_service.safe_time_map_.size(), 1);
  ASSERT_EQ(safe_time_service.safe_time_map_[db1], ht1);
  ASSERT_EQ(safe_time_service.entries_to_delete_.size(), 0);

  auto db1_none = ASSERT_RESULT(GetXClusterSafeTimeWithNoFilter(safe_time_service, db1));
  auto db1_ddlqueue = ASSERT_RESULT(GetXClusterSafeTimeFilterOutDdlQueue(safe_time_service, db1));
  ASSERT_EQ(db1_none, ht1);
  ASSERT_EQ(db1_ddlqueue, ht2);  // leader safe time

  // Add a new tablet in.
  safe_time_service.consumer_registry_[t2] = db1;
  safe_time_service.table_entries_[t2] = ht3;

  ASSERT_OK(ComputeSafeTime(safe_time_service));
  ASSERT_EQ(safe_time_service.safe_time_map_.size(), 1);
  ASSERT_EQ(safe_time_service.safe_time_map_[db1], ht1);

  db1_none = ASSERT_RESULT(GetXClusterSafeTimeWithNoFilter(safe_time_service, db1));
  db1_ddlqueue = ASSERT_RESULT(GetXClusterSafeTimeFilterOutDdlQueue(safe_time_service, db1));
  ASSERT_EQ(db1_none, ht1);
  ASSERT_EQ(db1_ddlqueue, ht3);

  // Remove second tablet. Safe time should not regress.
  safe_time_service.consumer_registry_.erase(t2);
  safe_time_service.table_entries_.erase(t2);

  ASSERT_OK(ComputeSafeTime(safe_time_service));
  ASSERT_EQ(safe_time_service.safe_time_map_.size(), 1);
  ASSERT_EQ(safe_time_service.safe_time_map_[db1], ht1);

  db1_none = ASSERT_RESULT(GetXClusterSafeTimeWithNoFilter(safe_time_service, db1));
  db1_ddlqueue = ASSERT_RESULT(GetXClusterSafeTimeFilterOutDdlQueue(safe_time_service, db1));
  ASSERT_EQ(db1_none, ht1);
  ASSERT_EQ(db1_ddlqueue, ht3);
}

TEST_F(XClusterSafeTimeServiceTest, SafeTimeLagAndSkew) {
  constexpr uint64_t kNowMicros = 100'000'000;
  const auto safe_time = HybridTime::FromMicros(kNowMicros - 7'000'000);
  const auto max_safe_time = HybridTime::FromMicros(kNowMicros - 2'000'000);

  auto lag_and_skew = xcluster::ComputeSafeTimeLagAndSkew(safe_time, max_safe_time, kNowMicros);
  ASSERT_TRUE(lag_and_skew.has_value());
  ASSERT_EQ(lag_and_skew->lag_ms, 7000);
  ASSERT_EQ(lag_and_skew->skew_ms, 5000);

  // A safe time from a clock that is ahead has no lag.
  lag_and_skew = xcluster::ComputeSafeTimeLagAndSkew(
      safe_time, max_safe_time, safe_time.GetPhysicalValueMicros() - 1);
  ASSERT_TRUE(lag_and_skew.has_value());
  ASSERT_EQ(lag_and_skew->lag_ms, 0);
  ASSERT_EQ(lag_and_skew->skew_ms, 5000);

  // Nothing to report until every tablet of the namespace has a safe time.
  ASSERT_FALSE(
      xcluster::ComputeSafeTimeLagAndSkew(ht_invalid, max_safe_time, kNowMicros).has_value());
  ASSERT_FALSE(xcluster::ComputeSafeTimeLagAndSkew(safe_time, ht_invalid, kNowMicros).has_value());
}

// A namespace is published under the gauges of each kind that it is, on an entity of its own for
// each, and under no others. One that is both an xCluster target and has a CDC table has the same
// values under both.
TEST_F(XClusterSafeTimeServiceTest, MetricsByKind) {
  MetricRegistry metric_registry;
  XClusterSafeTimeServiceMocked safe_time_service;
  const NamespaceId db3 = "db3";
  safe_time_service.consumer_registry_ = default_consumer_registry;
  safe_time_service.consumer_registry_[t4] = db3;
  // db1 is an xCluster target, db2 has a CDC table and db3 is both.
  safe_time_service.SetUpMetrics(&metric_registry, {db1, db3}, {db2, db3});

  const auto now_micros = GetCurrentTimeMicros();
  const auto seconds_ago = [now_micros](int64_t seconds) {
    return HybridTime::FromMicros(now_micros - seconds * 1'000'000);
  };
  safe_time_service.table_entries_[t1] = seconds_ago(10);
  safe_time_service.table_entries_[t2] = seconds_ago(20);
  safe_time_service.table_entries_[t3] = seconds_ago(50);
  safe_time_service.table_entries_[t4] = seconds_ago(30);
  ASSERT_OK(safe_time_service.ComputeSafeTime(dummy_leader_term, /* update_metrics= */ true));

  auto* db1_xcluster = safe_time_service.TEST_GetMetricsForNamespace(db1);
  ASSERT_NE(db1_xcluster, nullptr);
  ASSERT_EQ(db1_xcluster->entity()->id(), db1);
  ASSERT_STREQ(db1_xcluster->consumer_safe_time_lag->prototype()->name(), "consumer_safe_time_lag");
  ASSERT_GE(db1_xcluster->consumer_safe_time_lag->value(), 10000);
  ASSERT_EQ(db1_xcluster->consumer_safe_time_skew->value(), 0);
  ASSERT_EQ(safe_time_service.TEST_GetCdcTableMetricsForNamespace(db1), nullptr);

  ASSERT_EQ(safe_time_service.TEST_GetMetricsForNamespace(db2), nullptr);
  auto* db2_cdc = safe_time_service.TEST_GetCdcTableMetricsForNamespace(db2);
  ASSERT_NE(db2_cdc, nullptr);
  ASSERT_EQ(db2_cdc->entity()->id(), "cdc_table:db2");
  ASSERT_STREQ(db2_cdc->consumer_safe_time_lag->prototype()->name(), "cdc_consumer_safe_time_lag");
  ASSERT_STREQ(
      db2_cdc->consumer_safe_time_skew->prototype()->name(), "cdc_consumer_safe_time_skew");
  ASSERT_GE(db2_cdc->consumer_safe_time_lag->value(), 50000);
  ASSERT_EQ(db2_cdc->consumer_safe_time_skew->value(), 30000);

  auto* db3_xcluster = safe_time_service.TEST_GetMetricsForNamespace(db3);
  auto* db3_cdc = safe_time_service.TEST_GetCdcTableMetricsForNamespace(db3);
  ASSERT_NE(db3_xcluster, nullptr);
  ASSERT_NE(db3_cdc, nullptr);
  ASSERT_NE(db3_xcluster->entity().get(), db3_cdc->entity().get());
  ASSERT_GE(db3_xcluster->consumer_safe_time_lag->value(), 30000);
  ASSERT_EQ(
      db3_xcluster->consumer_safe_time_lag->value(), db3_cdc->consumer_safe_time_lag->value());
  ASSERT_EQ(
      db3_xcluster->consumer_safe_time_skew->value(), db3_cdc->consumer_safe_time_skew->value());

  // db2 is no longer polled, and db3 no longer has a CDC table.
  safe_time_service.consumer_registry_.erase(t2);
  safe_time_service.consumer_registry_.erase(t3);
  safe_time_service.SetUpMetrics(&metric_registry, {db1, db3}, {});
  ASSERT_OK(safe_time_service.ComputeSafeTime(dummy_leader_term, /* update_metrics= */ true));
  ASSERT_EQ(safe_time_service.TEST_GetCdcTableMetricsForNamespace(db2), nullptr);
  ASSERT_EQ(safe_time_service.TEST_GetCdcTableMetricsForNamespace(db3), nullptr);
  ASSERT_NE(safe_time_service.TEST_GetMetricsForNamespace(db1), nullptr);
  ASSERT_NE(safe_time_service.TEST_GetMetricsForNamespace(db3), nullptr);
}

using SafeTimeTablePKTest = YBTest;

TEST_F(SafeTimeTablePKTest, Creation) {
  xcluster::ReplicationGroupId group_id{"replication_group_id"};
  TabletId tablet_id{"tablet_id"};

  auto stream_id = xrepl::StreamId::GenerateRandom();

  // When the producer table ID is not a sequence alias
  {
    TableId table_id{"producer_table_id"};
    SafeTimeTablePK input = ASSERT_RESULT(xcluster::SafeTimeTablePK::FromProducerTabletInfo(
        group_id, tablet_id, table_id, stream_id));
    EXPECT_EQ(input.replication_group_id(), group_id);
    EXPECT_EQ(input.tablet_id(), tablet_id);
    EXPECT_EQ(input.stream_id(), stream_id);
    EXPECT_EQ(input.TEST_sequences_data_namespace_id(), "");
  }

  // When the producer table ID is a sequence alias
  {
    NamespaceId namespace_id = "00004000000030008000000000000000";
    TableId table_id = xcluster::GetSequencesDataAliasForNamespace(namespace_id);
    SafeTimeTablePK input = ASSERT_RESULT(xcluster::SafeTimeTablePK::FromProducerTabletInfo(
        group_id, tablet_id, table_id, stream_id));
    EXPECT_EQ(input.replication_group_id(), group_id);
    EXPECT_EQ(input.tablet_id(), tablet_id);
    EXPECT_EQ(input.stream_id(), stream_id);
    EXPECT_EQ(input.TEST_sequences_data_namespace_id(), namespace_id);
  }
}

TEST_F(SafeTimeTablePKTest, Encoding) {
  xcluster::ReplicationGroupId group_id{"replication_group_id"};
  TabletId tablet_id{"tablet_id"};
  TableId normal_table_id{"producer_table_id"};
  NamespaceId namespace_id{"00004000000030008000000000000000"};
  TableId sequence_table_id = xcluster::GetSequencesDataAliasForNamespace(namespace_id);
  auto stream_id = xrepl::StreamId::GenerateRandom();

  // When the producer table ID is not a sequence alias
  SafeTimeTablePK input1 = ASSERT_RESULT(xcluster::SafeTimeTablePK::FromProducerTabletInfo(
      group_id, tablet_id, normal_table_id, stream_id));
  SafeTimeTablePK output1 = ASSERT_RESULT(xcluster::SafeTimeTablePK::FromSafeTimeTableRow(
      input1.replication_group_id_column_value(), input1.tablet_id_column_value()));
  EXPECT_EQ(input1, output1);
  EXPECT_EQ(input1.tablet_id_column_value(), Format("stream.$0.$1", stream_id, tablet_id));

  // When the producer table ID is a sequence alias
  SafeTimeTablePK input2 = ASSERT_RESULT(xcluster::SafeTimeTablePK::FromProducerTabletInfo(
      group_id, tablet_id, sequence_table_id, stream_id));
  SafeTimeTablePK output2 = ASSERT_RESULT(xcluster::SafeTimeTablePK::FromSafeTimeTableRow(
      input2.replication_group_id_column_value(), input2.tablet_id_column_value()));
  EXPECT_EQ(input2, output2);
  // Check encoded tablet_id column value is pleasing to humans.
  EXPECT_EQ(
      input2.tablet_id_column_value(),
      Format("stream.$0.sequence.$1.$2", stream_id, namespace_id, tablet_id));

  // Verify we can distinguish the two cases.
  EXPECT_NE(output1, output2);

  SafeTimeTablePK other_stream = ASSERT_RESULT(xcluster::SafeTimeTablePK::FromProducerTabletInfo(
      group_id, tablet_id, normal_table_id, xrepl::StreamId::GenerateRandom()));
  EXPECT_NE(input1, other_stream);
  EXPECT_NE(input1.tablet_id_column_value(), other_stream.tablet_id_column_value());
}

// The streams of the CDC table, one per database, all poll the sys catalog tablet. Their keys must
// differ even before xcluster_safe_time_table_include_stream_id is promoted.
TEST_F(SafeTimeTablePKTest, CdcTableKeyHasStreamWithoutFlag) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_xcluster_safe_time_table_include_stream_id) = false;
  const TabletId tablet_id{"tablet_id"};
  const auto stream_id1 = xrepl::StreamId::GenerateRandom();
  const auto stream_id2 = xrepl::StreamId::GenerateRandom();

  const auto cdc_table_key1 = ASSERT_RESULT(xcluster::SafeTimeTablePK::FromProducerTabletInfo(
      xcluster::kCdcTableReplicationGroupId, tablet_id, /* producer_table_id= */ "", stream_id1));
  const auto cdc_table_key2 = ASSERT_RESULT(xcluster::SafeTimeTablePK::FromProducerTabletInfo(
      xcluster::kCdcTableReplicationGroupId, tablet_id, /* producer_table_id= */ "", stream_id2));
  EXPECT_EQ(cdc_table_key1.stream_id(), stream_id1);
  EXPECT_NE(cdc_table_key1, cdc_table_key2);
  EXPECT_NE(cdc_table_key1.tablet_id_column_value(), cdc_table_key2.tablet_id_column_value());
  EXPECT_EQ(
      ASSERT_RESULT(xcluster::SafeTimeTablePK::FromSafeTimeTableRow(
          cdc_table_key1.replication_group_id_column_value(),
          cdc_table_key1.tablet_id_column_value())),
      cdc_table_key1);

  // The key of an xCluster replication group stays as it was.
  const auto xcluster_key = ASSERT_RESULT(xcluster::SafeTimeTablePK::FromProducerTabletInfo(
      xcluster::ReplicationGroupId("replication_group_id"), tablet_id, "producer_table_id",
      stream_id1));
  EXPECT_TRUE(xcluster_key.stream_id().IsNil());
  EXPECT_EQ(xcluster_key.tablet_id_column_value(), tablet_id);
}

TEST_F(SafeTimeTablePKTest, BadEncoding) {
  xcluster::ReplicationGroupId group_id{"replication_group_id"};
  const auto stream_id = xrepl::StreamId::GenerateRandom();

  std::vector<std::string> bad_tablet_id_column_values{
      "", "sequence.bad", "sequence.", "sequence..", "sequence.foo.", "sequence..foo", "stream.",
      "stream.no_separator", "stream..tablet_id", Format("stream.$0.", stream_id),
      Format("stream.$0.sequence.bad", stream_id),
      Format("stream.$0.tablet_id", xrepl::StreamId::Nil())};
  for (const auto& bad_value : bad_tablet_id_column_values) {
    SCOPED_TRACE(std::string("using bad value ") + bad_value);
#ifndef NDEBUG
    EXPECT_DEATH(
        { EXPECT_NOK(xcluster::SafeTimeTablePK::FromSafeTimeTableRow(group_id, bad_value)); },
        "Safe time table tablet ID column");
#else
    EXPECT_NOK(xcluster::SafeTimeTablePK::FromSafeTimeTableRow(group_id, bad_value));
#endif
  }

  // A stream ID that does not parse is an error rather than a DCHECK failure.
  EXPECT_NOK(xcluster::SafeTimeTablePK::FromSafeTimeTableRow(
      group_id, "stream.not_a_stream_id.tablet_id"));
}

}  // namespace master
}  // namespace yb
