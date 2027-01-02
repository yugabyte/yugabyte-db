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

#include <chrono>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <thread>

#include "yb/common/common_flags.h"
#include "yb/common/ddl_mode-test-util.h"
#include "yb/common/json_util.h"
#include "yb/common/pgsql_error.h"

#include "yb/master/master.h"
#include "yb/master/master_defaults.h"
#include "yb/master/master_heartbeat.pb.h"
#include "yb/master/mini_master.h"
#include "yb/master/sys_catalog.h"

#include "yb/tablet/tablet.h"
#include "yb/tablet/tablet_peer.h"

#include "yb/tserver/tablet_server.h"
#include "yb/tserver/mini_tablet_server.h"
#include "yb/tserver/tserver_service.pb.h"
#include "yb/tserver/tserver_shared_mem.h"

#include "yb/util/backoff_waiter.h"
#include "yb/util/curl_util.h"
#include "yb/util/metrics.h"
#include "yb/util/result.h"
#include "yb/util/status.h"
#include "yb/util/test_macros.h"
#include "yb/util/logging_test_util.h"
#include "yb/util/test_thread_holder.h"

#include "yb/yql/pgwrapper/libpq_utils.h"
#include "yb/yql/pgwrapper/pg_mini_test_base.h"
#include "yb/yql/pgwrapper/pg_test_utils.h"

METRIC_DECLARE_histogram(handler_latency_yb_tserver_TabletServerService_Read);
METRIC_DECLARE_counter(pg_response_cache_disable_calls);
METRIC_DECLARE_counter(pg_response_cache_entries_removed_by_gc);
METRIC_DECLARE_counter(pg_response_cache_hits);
METRIC_DECLARE_counter(pg_response_cache_lookup_only_hits);
METRIC_DECLARE_counter(pg_response_cache_lookup_only_misses);
METRIC_DECLARE_counter(pg_response_cache_send_away_asks);
METRIC_DECLARE_counter(pg_response_cache_send_aways);
METRIC_DECLARE_counter(pg_response_cache_gc_calls);
METRIC_DECLARE_counter(pg_response_cache_queries);
METRIC_DECLARE_counter(pg_response_cache_renew_hard);
METRIC_DECLARE_counter(pg_response_cache_renew_soft);
METRIC_DECLARE_counter(ysql_catalog_prefetch_rejections);
METRIC_DECLARE_counter(ysql_catalog_prefetch_new_admissions);
METRIC_DECLARE_gauge_int64(ysql_catalog_prefetches_in_progress);

DECLARE_bool(ysql_enable_read_request_caching);
DECLARE_bool(ysql_minimal_catalog_caches_preload);
DECLARE_bool(ysql_catalog_preload_additional_tables);
DECLARE_bool(ysql_use_relcache_file);
DECLARE_bool(ysql_yb_enable_invalidation_messages);
DECLARE_bool(ysql_enable_read_request_cache_for_connection_auth);
DECLARE_bool(ysql_enable_auto_analyze);
DECLARE_string(ysql_catalog_preload_additional_table_list);
DECLARE_uint64(ysql_catalog_prefetch_row_limit);
DECLARE_uint64(TEST_pg_response_cache_catalog_read_time_usec);
DECLARE_uint64(TEST_committed_history_cutoff_initial_value_usec);
DECLARE_uint32(pg_cache_response_renew_soft_lifetime_limit_ms);
DECLARE_uint64(pg_response_cache_size_bytes);
DECLARE_uint32(pg_response_cache_size_percentage);
DECLARE_int32(pgsql_proxy_webserver_port);
DECLARE_bool(ysql_enable_relcache_init_optimization);
DECLARE_uint32(ysql_max_invalidation_message_queue_size);
DECLARE_bool(TEST_pg_response_cache_force_lookup_only_miss);
DECLARE_bool(TEST_pg_response_cache_force_lookup_only_miss_on_final_request);
DECLARE_bool(TEST_pg_response_cache_keep_claim_past_completion);
DECLARE_bool(TEST_pg_response_cache_pause_fill);
DECLARE_bool(TEST_fail_cached_connection_prefetch);
DECLARE_bool(TEST_pause_uncached_connection_prefetch);
DECLARE_bool(ysql_yb_enable_stale_catalog_prefetch);
DECLARE_uint64(ysql_catalog_prefetch_row_limit);
DECLARE_string(ysql_pg_conf_csv);
DECLARE_int32(ysql_client_read_write_timeout_ms);
DECLARE_int32(pg_client_extra_timeout_ms);
DECLARE_int32(ysql_max_connections);
DECLARE_int32(TEST_ysql_catalog_prefetch_rejections_to_inject);
DECLARE_int32(master_max_concurrent_ysql_catalog_prefetches);
DECLARE_uint32(master_new_ysql_catalog_prefetch_percent);
DECLARE_int32(TEST_ysql_catalog_prefetch_load_override);

using namespace std::literals;

using yb::common::GetMemberAsStr;
using yb::common::GetMemberAsArray;
using yb::common::ParseJson;

namespace yb::pgwrapper {

constexpr auto qpmTableName1 = "qpm_test1";
constexpr auto qpmTableName2 = "qpm_test2";

namespace {

Status EnableCatCacheEventLogging(PGConn* conn) {
  return conn->Execute("SET yb_debug_log_catcache_events = ON");
}

struct Configuration {
  bool enable_read_request_caching() const { return response_cache_size_bytes.has_value(); }

  const bool minimal_catalog_caches_preload = false;
  const std::optional<uint64_t> response_cache_size_bytes = std::nullopt;
  const std::string_view preload_additional_catalog_list = {};
  const bool preload_additional_catalog_tables = false;
  const bool use_relcache_file = true;
  const bool enable_invalidation_messages = false;
  const bool enable_read_request_cache_for_connection_auth = false;
};

struct MetricCounters {
  struct ResponseCache {
    size_t queries;
    size_t hits;
    size_t lookup_only_hits;
    size_t lookup_only_misses;
    size_t send_away_asks;
    size_t send_aways;
    size_t renew_soft;
    size_t renew_hard;
    size_t gc_calls;
    size_t entries_removed_by_gc;
    size_t disable_calls;
  };

  ResponseCache cache;
  size_t master_read_rpc;
};

struct MetricCountersDescriber : public MetricWatcherDeltaDescriberTraits<MetricCounters, 12> {
  MetricCountersDescriber(
      std::reference_wrapper<const MetricEntity> master_metric,
      std::reference_wrapper<const MetricEntity> tserver_metric)
      : descriptors{
          Descriptor{
              &delta.master_read_rpc, master_metric,
              METRIC_handler_latency_yb_tserver_TabletServerService_Read},
          Descriptor{
              &delta.cache.queries, tserver_metric, METRIC_pg_response_cache_queries},
          Descriptor{
              &delta.cache.hits, tserver_metric, METRIC_pg_response_cache_hits},
          Descriptor{
              &delta.cache.lookup_only_hits, tserver_metric,
              METRIC_pg_response_cache_lookup_only_hits},
          Descriptor{
              &delta.cache.lookup_only_misses, tserver_metric,
              METRIC_pg_response_cache_lookup_only_misses},
          Descriptor{
              &delta.cache.send_away_asks, tserver_metric,
              METRIC_pg_response_cache_send_away_asks},
          Descriptor{
              &delta.cache.send_aways, tserver_metric,
              METRIC_pg_response_cache_send_aways},
          Descriptor{
              &delta.cache.renew_soft, tserver_metric, METRIC_pg_response_cache_renew_soft},
          Descriptor{
              &delta.cache.renew_hard, tserver_metric, METRIC_pg_response_cache_renew_hard},
          Descriptor{
              &delta.cache.gc_calls, tserver_metric, METRIC_pg_response_cache_gc_calls},
          Descriptor{
              &delta.cache.entries_removed_by_gc,
              tserver_metric, METRIC_pg_response_cache_entries_removed_by_gc},
          Descriptor{
              &delta.cache.disable_calls,
              tserver_metric, METRIC_pg_response_cache_disable_calls}}
  {}

  DeltaType delta;
  Descriptors descriptors;
};

class PgCatalogPerfTestBase : public PgMiniTestBase {
 public:
  virtual ~PgCatalogPerfTestBase() = default;

 protected:
  void SetUp() override {
    auto config = GetConfig();
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_enable_read_request_caching) =
        config.enable_read_request_caching();
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_minimal_catalog_caches_preload) =
        config.minimal_catalog_caches_preload;
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_pg_response_cache_size_percentage) = 0;
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_catalog_preload_additional_tables) =
        config.preload_additional_catalog_tables;
    if (config.response_cache_size_bytes.has_value()) {
      ANNOTATE_UNPROTECTED_WRITE(FLAGS_pg_response_cache_size_bytes) =
          *config.response_cache_size_bytes;
    }
    if (!config.preload_additional_catalog_list.empty()) {
      ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_catalog_preload_additional_table_list) =
          std::string(config.preload_additional_catalog_list);
    }
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_use_relcache_file) = config.use_relcache_file;
    // When invalidation messages are used, this test does not use the tserver response
    // cache for the general catalog preload and the test will timeout if we wait for
    // response cache counters to become greater than 0.
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_yb_enable_invalidation_messages) =
        config.enable_invalidation_messages;
    ANNOTATE_UNPROTECTED_WRITE(
        FLAGS_ysql_enable_read_request_cache_for_connection_auth) =
        config.enable_read_request_cache_for_connection_auth;

    // The new DDL mode requires invalidation messages (see the gflag validators in
    // common_flags.cc), so follow whether they are turned on/ off above.
    ToggleDDLMode(/* use_legacy = */ !config.enable_invalidation_messages);

    // Auto-Analyze runs ANALYZEs and increments catalog version, causing more response cache
    // queires. Disable auto-analyze for more stable test results.
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_enable_auto_analyze) = false;
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_enable_relcache_init_optimization) = false;
    PgMiniTestBase::SetUp();
    // The tests assert exact master read RPC deltas, so keep the bootstrap's reads and the ASH
    // collector's startup reads out of every window. The collector sets its application_name only
    // after its connection setup has finished.
    ASSERT_OK(WaitForListenNotifyBootstrap());
    // Query from yb_system so that the first connection to the test database stays cold.
    auto conn = ASSERT_RESULT(ConnectToDB(master::kYbSystemDbName));
    ASSERT_OK(WaitFor([&conn]() -> Result<bool> {
      return conn.FetchRow<bool>(
          "SELECT NOT current_setting('yb_enable_ash')::bool OR EXISTS("
          "SELECT 1 FROM pg_stat_activity WHERE application_name = 'yb_ash collector')");
    }, 30s * kTimeMultiplier, "ASH collector startup"));
    metrics_.emplace(*cluster_->mini_master()->master()->metric_entity(),
                     *cluster_->mini_tablet_server(0)->server()->metric_entity());
  }

  size_t NumTabletServers() override {
    return 1;
  }

  Result<uint64_t> CacheRefreshRPCCount() {
    auto conn = VERIFY_RESULT(Connect());
    RETURN_NOT_OK(EnableCatCacheEventLogging(&conn));
    auto conn_aux = VERIFY_RESULT(Connect());
    RETURN_NOT_OK(EnableCatCacheEventLogging(&conn_aux));
    RETURN_NOT_OK(conn_aux.Execute("CREATE TABLE t (k INT)"));
    RETURN_NOT_OK(conn_aux.Execute("ALTER TABLE t ADD COLUMN v INT"));
    // Catalog version was increased by the conn_aux but conn may not detect this immediately.
    // So run simplest possible query which doesn't produce RPC in a loop until number of
    // RPC will be greater than 0.
    for (;;) {
      const auto result = VERIFY_RESULT(metrics_->Delta([&conn] {
        return conn.Execute("ROLLBACK");
      })).master_read_rpc;
      if (result) {
        return result;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(30));
    }
    return STATUS(RuntimeError, "Unreachable statement");
  }

  using AfterCacheRefreshFunctor = std::function<Status(PGConn*)>;

  Result<uint64_t> RPCCountAfterCacheRefresh(const AfterCacheRefreshFunctor& functor) {
    auto conn = VERIFY_RESULT(Connect());
    RETURN_NOT_OK(conn.Execute("CREATE TABLE cache_refresh_trigger (k INT)"));
    // Force version increment. Next new connection will do cache refresh on start.
    RETURN_NOT_OK(conn.Execute("ALTER TABLE cache_refresh_trigger ADD COLUMN v INT"));
    auto aux_conn = VERIFY_RESULT(Connect());
    auto res = VERIFY_RESULT(metrics_->Delta([&functor, &aux_conn] {
      return functor(&aux_conn);
    })).master_read_rpc;
    RETURN_NOT_OK(conn.Execute("DROP TABLE cache_refresh_trigger"));
    return res;
  }

  Result<uint64_t> RPCCountOnStartUp(const std::string& db_name = {}) {
    auto res = VERIFY_RESULT(metrics_->Delta([this, &db_name] {
      return ResultToStatus(ConnectToDB(db_name));
    })).master_read_rpc;
    return res;
  }

  std::string GetQpmInsertQuery(const std::string& tableName, int val) {
    return yb::Format("INSERT INTO $0 VALUES($1)", tableName, val);
  }

  std::string GetQpmTrackConfig(bool qpmEnabled) {
    return yb::Format("SET yb_pg_stat_plans_track TO $0", (qpmEnabled ? "top" : "none"));
  }

  std::optional<MetricWatcher<MetricCountersDescriber>> metrics_;

 private:
  virtual Configuration GetConfig() const = 0;
};

class PgCatalogPerfBasicTest : public PgCatalogPerfTestBase {
 protected:
  // Test checks number of RPC to a master caused by the first INSERT stmt into a table with primary
  // key after cache refresh.
  void TestAfterCacheRefreshRPCCountOnInsert(size_t expected_master_rpc_count) {
    auto aux_conn = ASSERT_RESULT(Connect());
    ASSERT_OK(aux_conn.Execute("CREATE TABLE t (k INT PRIMARY KEY)"));
    auto master_rpc_count_for_insert = ASSERT_RESULT(RPCCountAfterCacheRefresh([](PGConn* conn) {
      return conn->Execute("INSERT INTO t VALUES(0)");
    }));
    ASSERT_EQ(master_rpc_count_for_insert, expected_master_rpc_count);
  }

  // Test checks number of RPC to a master caused by the first SELECT stmt from a table with primary
  // key after cache refresh.
  void TestAfterCacheRefreshRPCCountOnSelect(size_t expected_master_rpc_count) {
    auto aux_conn = ASSERT_RESULT(Connect());
    ASSERT_OK(aux_conn.Execute("CREATE TABLE t (k INT PRIMARY KEY)"));
    auto master_rpc_count_for_select = ASSERT_RESULT(RPCCountAfterCacheRefresh([](PGConn* conn) {
      VERIFY_RESULT(conn->Fetch("SELECT * FROM t"));
      return static_cast<Status>(Status::OK());
    }));
    ASSERT_EQ(master_rpc_count_for_select, expected_master_rpc_count);
  }

  // Test to verify the number of RPCs sent to the master during the first SELECT statement
  // execution on a table with a primary key and extended statistics after a cache refresh.
  // Presence of extended statistics triggers lookup against `pg_statistic_ext_data`.
  void TestAfterCacheRefreshRPCCountOnSelectWithExtStats(size_t expected_master_rpc_count) {
    auto aux_conn = ASSERT_RESULT(Connect());
    ASSERT_OK(aux_conn.Execute("CREATE TABLE t (k INT PRIMARY KEY, v INT)"));
    ASSERT_OK(aux_conn.Execute("CREATE STATISTICS extstats_t_k_v ON k, v FROM t"));
    auto master_rpc_count_for_select = ASSERT_RESULT(RPCCountAfterCacheRefresh([](PGConn* conn) {
      VERIFY_RESULT(conn->Fetch("SELECT * FROM t"));
      return static_cast<Status>(Status::OK());
    }));
    ASSERT_EQ(master_rpc_count_for_select, expected_master_rpc_count);
  }

  // Test to verify the number of RPCs sent to the master during the first SELECT statement with
  // aggregate functions after a cache refresh. Every distinct aggregate is looked up in
  // `pg_aggregate` via the AGGFNOID cache.
  void TestAfterCacheRefreshRPCCountOnSelectWithAggregates(size_t expected_master_rpc_count) {
    auto aux_conn = ASSERT_RESULT(Connect());
    ASSERT_OK(aux_conn.Execute("CREATE TABLE t (k INT PRIMARY KEY, v INT)"));
    auto master_rpc_count_for_select = ASSERT_RESULT(RPCCountAfterCacheRefresh([](PGConn* conn) {
      VERIFY_RESULT(conn->Fetch("SELECT count(*), sum(v), max(v) FROM t"));
      return static_cast<Status>(Status::OK());
    }));
    ASSERT_EQ(master_rpc_count_for_select, expected_master_rpc_count);
  }

  // Test checks that after an ANALYZE, a warm backend with the cost model on plans the tables the
  // ANALYZE did not touch without any RPC to a master, and the analyzed tables with one list read
  // of pg_statistic each rather than one read per column. The ANALYZE invalidates pg_statistic
  // rows of the analyzed tables only, but it also drops all of the backend's pg_statistic catcache
  // lists. A partitioned table only has stainherit = true rows, which the GROUP BY estimate reads,
  // and so does an inheritance parent whose rows are all in its child.
  void TestPlanRPCCountAfterAnalyzeOfOtherTable() {
    constexpr auto kNumColumns = 20;
    constexpr auto kAnalyzed = "analyzed";
    constexpr auto kNotReanalyzed = "not_reanalyzed";
    constexpr auto kNeverAnalyzed = "never_analyzed";
    constexpr auto kPartitioned = "partitioned";
    constexpr auto kInheritanceParent = "inheritance_parent";

    auto aux_conn = ASSERT_RESULT(Connect());
    std::string columns = "k INT PRIMARY KEY";
    std::string group_by_columns;
    for (int i = 1; i <= kNumColumns; ++i) {
      columns += Format(", c$0 INT", i);
      group_by_columns += Format("$0c$1", i == 1 ? "" : ", ", i);
    }
    for (const auto* table : {kAnalyzed, kNotReanalyzed, kNeverAnalyzed}) {
      ASSERT_OK(aux_conn.ExecuteFormat("CREATE TABLE $0 ($1)", table, columns));
    }
    ASSERT_OK(aux_conn.ExecuteFormat(
        "CREATE TABLE $0 ($1) PARTITION BY RANGE (k)", kPartitioned, columns));
    ASSERT_OK(aux_conn.ExecuteFormat(
        "CREATE TABLE $0_1 PARTITION OF $0 FOR VALUES FROM (MINVALUE) TO (MAXVALUE)",
        kPartitioned));
    ASSERT_OK(aux_conn.ExecuteFormat("CREATE TABLE $0 ($1)", kInheritanceParent, columns));
    ASSERT_OK(aux_conn.ExecuteFormat(
        "CREATE TABLE $0_child () INHERITS ($0)", kInheritanceParent));
    for (const auto& table : {
        std::string(kAnalyzed), std::string(kNotReanalyzed), std::string(kNeverAnalyzed),
        std::string(kPartitioned), Format("$0_child", kInheritanceParent)}) {
      ASSERT_OK(aux_conn.ExecuteFormat(
          "INSERT INTO $0 (k, c1) SELECT i, i FROM generate_series(1, 100) i", table));
    }
    ASSERT_OK(aux_conn.ExecuteFormat(
        "ANALYZE $0, $1, $2, $3, $3_child",
        kAnalyzed, kNotReanalyzed, kPartitioned, kInheritanceParent));

    auto conn = ASSERT_RESULT(Connect());
    ASSERT_OK(conn.Execute("SET yb_enable_cbo = on"));
    const auto plan_rpc_count =
        [this, &conn, &group_by_columns](const std::string& table) -> Result<uint64_t> {
      return VERIFY_RESULT(metrics_->Delta([&conn, &table, &group_by_columns] {
        return ResultToStatus(conn.FetchFormat(
            "EXPLAIN SELECT $0 FROM $1 GROUP BY $0", group_by_columns, table));
      })).master_read_rpc;
    };
    for (const auto* table :
         {kAnalyzed, kNotReanalyzed, kNeverAnalyzed, kPartitioned, kInheritanceParent}) {
      ASSERT_RESULT(plan_rpc_count(table));
      ASSERT_EQ(ASSERT_RESULT(plan_rpc_count(table)), 0) << table;
    }

    ASSERT_OK(aux_conn.ExecuteFormat(
        "ANALYZE $0, $1, ONLY $2", kAnalyzed, kPartitioned, kInheritanceParent));
    const auto target_version = ASSERT_RESULT(aux_conn.FetchRow<int64_t>(
        "SELECT current_version FROM pg_yb_catalog_version WHERE db_oid = "
        "(SELECT oid FROM pg_database WHERE datname = current_database())"));
    ASSERT_OK(LoggedWaitFor(
        [&conn, target_version]() -> Result<bool> {
          return VERIFY_RESULT(conn.FetchRow<int64_t>(
              "SELECT catalog_version FROM pg_stat_activity WHERE pid = pg_backend_pid()")) >=
              target_version;
        },
        30s, "backend applies the ANALYZE invalidation"));

    ASSERT_EQ(ASSERT_RESULT(plan_rpc_count(kNotReanalyzed)), 0);
    ASSERT_EQ(ASSERT_RESULT(plan_rpc_count(kNeverAnalyzed)), 0);
    ASSERT_EQ(ASSERT_RESULT(plan_rpc_count(kAnalyzed)), 1);
    ASSERT_EQ(ASSERT_RESULT(plan_rpc_count(kAnalyzed)), 0);
    // One list read for the partitioned table and one for its partition.
    ASSERT_EQ(ASSERT_RESULT(plan_rpc_count(kPartitioned)), 2);
    ASSERT_EQ(ASSERT_RESULT(plan_rpc_count(kPartitioned)), 0);
    // ANALYZE ONLY of an inheritance parent does not touch its child.
    ASSERT_EQ(ASSERT_RESULT(plan_rpc_count(kInheritanceParent)), 1);
    ASSERT_EQ(ASSERT_RESULT(plan_rpc_count(kInheritanceParent)), 0);
  }
};

constexpr auto kResponseCacheSize6MB = 6 * 1024 * 1024;
constexpr auto kPreloadCatalogList =
    "pg_cast,pg_inherits,pg_policy,pg_proc,pg_tablespace,pg_trigger"sv;
constexpr auto kExtendedTableList =
    "pg_cast,pg_inherits,pg_policy,pg_proc,pg_tablespace,pg_trigger,pg_statistic,pg_invalid"sv;
constexpr auto kShortTableList = "pg_inherits"sv;
constexpr auto kStatsTableList = "pg_statistic,pg_statistic_ext,pg_statistic_ext_data"sv;
constexpr auto kAggregateTableList = "pg_aggregate"sv;

// The stale catalog read needs the response cache to hold an older prefetch, and invalidation
// messages for the connection to catch up from it.
constexpr Configuration kConfigStalePrefetch{
    .response_cache_size_bytes = 0,
    // Connections only preload the catalog when YbCatalogPreloadRequired() says so, and without
    // this they do not, leaving a prefetch too small for the difference this measures to show
    // above the noise.
    .preload_additional_catalog_tables = true,
    .enable_invalidation_messages = true};

constexpr Configuration kConfigDefault;

constexpr Configuration kConfigMinPreload{.minimal_catalog_caches_preload = true};

constexpr Configuration kConfigWithUnlimitedCache{
    .response_cache_size_bytes = 0, .preload_additional_catalog_list = kPreloadCatalogList};

constexpr Configuration kConfigWithLimitedCache{
    .response_cache_size_bytes = kResponseCacheSize6MB,
    .preload_additional_catalog_list = kPreloadCatalogList};

constexpr Configuration kConfigWithPreloadAdditionalCatList{
    .response_cache_size_bytes = kResponseCacheSize6MB,
    .preload_additional_catalog_list = kExtendedTableList};

constexpr Configuration kConfigWithPreloadAdditionalCatTables{
    .response_cache_size_bytes = kResponseCacheSize6MB,
    .preload_additional_catalog_list = kPreloadCatalogList,
    .preload_additional_catalog_tables = true};

constexpr Configuration kConfigWithPreloadAdditionalCatBoth{
    .response_cache_size_bytes = kResponseCacheSize6MB,
    .preload_additional_catalog_list = kExtendedTableList,
    .preload_additional_catalog_tables = true};

constexpr Configuration kConfigPredictableMemoryUsage{
    .response_cache_size_bytes = 0,
    .use_relcache_file = false};

constexpr Configuration kConfigSmallPreload{
    .preload_additional_catalog_list = kShortTableList};

constexpr Configuration kConfigStatsPreload{
    .preload_additional_catalog_list = kStatsTableList};

constexpr Configuration kConfigAggregatePreload{
    .preload_additional_catalog_list = kAggregateTableList};

constexpr Configuration kConfigInvalMessages{.enable_invalidation_messages = true};

constexpr Configuration kConfigStatsPreloadInvalMessages{
    .preload_additional_catalog_list = kStatsTableList,
    .enable_invalidation_messages = true};

// Connection-auth cache (#32063). The connection-auth prefetch (pg_authid,
// pg_database, ...) is served from the tserver response cache. Applies to
// both connection manager auth backends and regular backends; the test runs
// without connection manager.
constexpr Configuration kConfigConnectionAuthCache{
    .response_cache_size_bytes = kResponseCacheSize6MB,
    .enable_invalidation_messages = true,
    .enable_read_request_cache_for_connection_auth = true};

// Same as above but with the connection-auth cache disabled.
constexpr Configuration kConfigConnectionAuthCacheDisabled{
    .response_cache_size_bytes = kResponseCacheSize6MB,
    .enable_invalidation_messages = true,
    .enable_read_request_cache_for_connection_auth = false};

template<class Base, const Configuration& Config>
class ConfigurableTest : public Base {
 private:
  Configuration GetConfig() const override {
    return Config;
  }
};

using PgCatalogPerfTest = ConfigurableTest<PgCatalogPerfBasicTest, kConfigDefault>;
using PgCatalogMinPreloadTest = ConfigurableTest<PgCatalogPerfBasicTest, kConfigMinPreload>;
using PgStatsPreloadTest = ConfigurableTest<PgCatalogPerfBasicTest, kConfigStatsPreload>;
using PgAggregatePreloadTest = ConfigurableTest<PgCatalogPerfBasicTest, kConfigAggregatePreload>;
using PgInvalMessagesTest = ConfigurableTest<PgCatalogPerfBasicTest, kConfigInvalMessages>;
using PgStatsPreloadInvalMessagesTest =
    ConfigurableTest<PgCatalogPerfBasicTest, kConfigStatsPreloadInvalMessages>;
using PgCatalogWithUnlimitedCachePerfTest =
    ConfigurableTest<PgCatalogPerfTestBase, kConfigWithUnlimitedCache>;
using PgCatalogWithLimitedCachePerfTest =
    ConfigurableTest<PgCatalogPerfTestBase, kConfigWithLimitedCache>;
using PgPreloadAdditionalCatListTest =
    ConfigurableTest<PgCatalogPerfTestBase, kConfigWithPreloadAdditionalCatList>;
using PgPreloadAdditionalCatTablesTest =
    ConfigurableTest<PgCatalogPerfTestBase, kConfigWithPreloadAdditionalCatTables>;
using PgPreloadAdditionalCatBothTest =
    ConfigurableTest<PgCatalogPerfTestBase, kConfigWithPreloadAdditionalCatBoth>;
using PgPredictableMemoryUsageTest =
    ConfigurableTest<PgCatalogPerfTestBase, kConfigPredictableMemoryUsage>;
using PgSmallPreloadTest =
    ConfigurableTest<PgCatalogPerfTestBase, kConfigSmallPreload>;
using PgConnectionAuthCacheTest =
    ConfigurableTest<PgCatalogPerfTestBase, kConfigConnectionAuthCache>;
using PgConnectionAuthCacheDisabledTest =
    ConfigurableTest<PgCatalogPerfTestBase, kConfigConnectionAuthCacheDisabled>;

class PgCatalogWithStaleResponseCacheTest : public PgCatalogWithUnlimitedCachePerfTest {
 protected:
  void SetUp() override {
    constexpr uint64_t kHistoryCutoffInitialValue = 10000000;
    ANNOTATE_UNPROTECTED_WRITE(
        FLAGS_TEST_committed_history_cutoff_initial_value_usec) = kHistoryCutoffInitialValue;
    // Substitute catalog_read_time in cached responses with value lower than history cutoff to
    // get 'Snapshot too old' error on attempt to read at this read time.
    ANNOTATE_UNPROTECTED_WRITE(
        FLAGS_TEST_pg_response_cache_catalog_read_time_usec) = kHistoryCutoffInitialValue - 1;
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_pg_cache_response_renew_soft_lifetime_limit_ms) =
        ReleaseVsDebugVsAsanVsTsan(1000, 5000, 5000, 10000);
    // Page the relcache preload's prefetch so that the 'Snapshot too old' error hits one of its
    // later pages, before any relcache entry is built. A retry after relcache entries exist trips
    // an assert in the relcache preload (GH#34493).
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_catalog_prefetch_row_limit) = kStaleCachePrefetchRowLimit;
    PgCatalogWithUnlimitedCachePerfTest::SetUp();
  }

  static constexpr uint64_t kStaleCachePrefetchRowLimit = 1024;
};

class PgCatalogTempNamespaceReuseTest : public PgCatalogWithUnlimitedCachePerfTest {
 protected:
  static constexpr size_t kMaxConnections = 10;

  // Temp namespace name is derived from the backend's PGPROC slot (MyProcNumber). Keep the number
  // of slots small to find a connection that gets the slot of a closed connection quickly.
  void SetUp() override {
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_max_connections) = kMaxConnections;
    PgCatalogWithUnlimitedCachePerfTest::SetUp();
  }

  static Result<int32_t> GetProcNumber(PGConn& conn) {
    return conn.FetchRow<int32_t>(
        "SELECT s.id FROM pg_stat_get_backend_idset() AS s(id) "
        "WHERE pg_stat_get_backend_pid(s.id) = pg_backend_pid()");
  }
};

constexpr uint64_t kFirstConnectionRPCCountDefault = 3;
constexpr uint64_t kFirstConnectionRPCCountWithAdditionalTables = 4;
// Fixtures that preload an additional-table list scan a bigger group, which
// spills one more page and so costs one extra paging-continuation read.
constexpr uint64_t kFirstConnectionRPCCountAdditionalCatPreload =
    kFirstConnectionRPCCountWithAdditionalTables + 1;
constexpr uint64_t kFirstConnectionRPCCountWithSmallPreload = 3;
constexpr uint64_t kSubsequentConnectionRPCCount = 2;
constexpr uint64_t kFirstConnectionRPCCountNoRelcacheFile = 4;
static_assert(kFirstConnectionRPCCountDefault <= kFirstConnectionRPCCountWithAdditionalTables);

// Helper class to fetch number of client connection via pgsql proxy webserver.
class ClientConnectionsCountFetcher {
 public:
  explicit ClientConnectionsCountFetcher(const HostPort& pg_host_port, MonoDelta initial_delay)
      : url_(Format("http://$0:$1/rpcz", pg_host_port.host(), FLAGS_pgsql_proxy_webserver_port)),
        initial_delay_(initial_delay) {}

  Result<size_t> operator()() {
    // Webserver start processing requests with some delay after cluster start.
    // To solve this WaitFor is used.
    faststring buf;
    RETURN_NOT_OK(WaitFor(
        [this, &buf]() -> Result<bool> {
          return curl_.FetchURL(url_, &buf).ok();
        },
        5s, "Requesting /rpcz", initial_delay_));
    const auto doc = VERIFY_RESULT(ParseJson(std::string_view(buf.char_data(), buf.size())));
    size_t result = 0;
    for (const auto& conn : VERIFY_RESULT(GetMemberAsArray(doc, "connections"))) {
      if (VERIFY_RESULT(GetMemberAsStr(conn, "backend_type")) == "client backend") {
        ++result;
      }
    }
    return result;
  }

 private:
  EasyCurl curl_;
  const std::string url_;
  const MonoDelta initial_delay_;
};

// A counter from the postgres metrics endpoint, which the yb_pg_metrics extension serves. The
// per-backend counters only reach it when a backend finishes a statement, so a caller has to have
// run one.
Result<int64_t> FetchPgMetricCount(const HostPort& pg_host_port, std::string_view suffix) {
  EasyCurl curl;
  faststring buf;
  const auto url = Format(
      "http://$0:$1/metrics", pg_host_port.host(), FLAGS_pgsql_proxy_webserver_port);
  RETURN_NOT_OK(WaitFor(
      [&curl, &url, &buf]() -> Result<bool> { return curl.FetchURL(url, &buf).ok(); },
      5s, "Requesting postgres /metrics", 100ms));
  const auto doc = VERIFY_RESULT(ParseJson(std::string_view(buf.char_data(), buf.size())));
  SCHECK(doc.IsArray(), IllegalState, "postgres /metrics did not return an array");
  for (const auto& entry : doc.GetArray()) {
    if (!entry.IsObject() || !entry.HasMember("metrics") || !entry["metrics"].IsArray()) {
      continue;
    }
    for (const auto& metric : entry["metrics"].GetArray()) {
      if (!metric.IsObject() || !metric.HasMember("name") || !metric["name"].IsString() ||
          !metric.HasMember("count") || !metric["count"].IsInt64()) {
        continue;
      }
      const std::string_view name(
          metric["name"].GetString(), metric["name"].GetStringLength());
      if (name.ends_with(suffix)) {
        return metric["count"].GetInt64();
      }
    }
  }
  return STATUS_FORMAT(NotFound, "No postgres metric ending in $0", suffix);
}

Status WaitForAllClientConnectionsClosure(const HostPort& pg_host_port) {
  static constexpr auto kInitialDelay = 100ms;
  ClientConnectionsCountFetcher connection_count_fetcher(pg_host_port, kInitialDelay);

  return WaitFor(
      [&connection_count_fetcher]() -> Result<bool> {
        return !VERIFY_RESULT(connection_count_fetcher());
      }, 30s, "Client connections closure", kInitialDelay);
}

// The level travels master -> heartbeat -> this tserver's shared memory, so setting the override
// is not enough; a heartbeat has to land before a backend can observe it.
Status SetSharedPrefetchLoad(MiniCluster& cluster, master::YsqlCatalogPrefetchLoadPB load) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_ysql_catalog_prefetch_load_override) = load;
  return LoggedWaitFor(
      [&cluster, load] {
        return cluster.mini_tablet_server(0)->server()->shared_object()
                   ->ysql_catalog_prefetch_load() == static_cast<uint32_t>(load);
      },
      30s, Format("shared prefetch load to become $0", load));
}

} // namespace

// Test checks the number of RPC for very first and subsequent connection to same t-server.
// Very first connection prepares local cache file while subsequent connections doesn't do this.
// As a result number of RPCs has huge difference.
// Note: Also subsequent connections doesn't preload the cache. This maybe changed in future.
//       Number of RPCs in all the tests are not the constants and they can be changed in future.
TEST_F(PgCatalogPerfTest, StartupRPCCount) {
  const auto first_connect_rpc_count = ASSERT_RESULT(RPCCountOnStartUp());
  ASSERT_EQ(first_connect_rpc_count, kFirstConnectionRPCCountDefault);
  const auto subsequent_connect_rpc_count = ASSERT_RESULT(RPCCountOnStartUp());
  ASSERT_EQ(subsequent_connect_rpc_count, kSubsequentConnectionRPCCount);
}

// Dropping the last trigger of a table leaves relhastriggers set in pg_class. A connection that
// preloads the relcache must not read the (empty) trigger list of such a table from the master
// again.
TEST_F(PgCatalogPerfTest, StartupRPCCountWithStaleRelHasTriggers) {
  {
    auto conn = ASSERT_RESULT(Connect());
    ASSERT_OK(conn.Execute("CREATE TABLE p (k INT PRIMARY KEY)"));
    ASSERT_OK(conn.Execute("CREATE TABLE c (k INT REFERENCES p)"));
    ASSERT_OK(conn.Execute("ALTER TABLE c DROP CONSTRAINT c_k_fkey"));
    ASSERT_EQ(ASSERT_RESULT(conn.FetchRow<int64_t>(
        "SELECT COUNT(*) FROM pg_class WHERE relname IN ('p', 'c') AND relhastriggers")), 2);
  }
  // The DDL above invalidated the relcache init file, so this connection preloads the relcache.
  const auto rpc_count = ASSERT_RESULT(RPCCountOnStartUp());
  ASSERT_EQ(rpc_count, kFirstConnectionRPCCountDefault);
}

// Test checks number of RPC in case of cache refresh without partitioned tables.
TEST_F(PgCatalogPerfTest, CacheRefreshRPCCountWithoutPartitionTables) {
  const auto cache_refresh_rpc_count = ASSERT_RESULT(CacheRefreshRPCCount());
  ASSERT_EQ(cache_refresh_rpc_count, 1);
}

// Test checks number of RPC in case of cache refresh with partitioned tables.
TEST_F(PgCatalogPerfTest, CacheRefreshRPCCountWithPartitionTables) {
  auto conn = ASSERT_RESULT(Connect());
  for (size_t ti = 0; ti < 3; ++ti) {
    ASSERT_OK(conn.ExecuteFormat("CREATE TABLE t$0 (r INT, v INT) PARTITION BY RANGE(r)", ti));
    for (size_t pi = 0; pi < 3; ++pi) {
      ASSERT_OK(conn.ExecuteFormat(
          "CREATE TABLE t$0_p$1 PARTITION OF t$0 FOR VALUES FROM ($2) TO ($3)",
          ti, pi, 100 * pi + 1, 100 * (pi + 1)));
    }
  }

  constexpr auto kTableWithCastInPartitioning = "t_with_cast";
  ASSERT_OK(conn.ExecuteFormat(
      "CREATE TABLE $0 (d DATE, v INT) PARTITION BY RANGE(EXTRACT(month FROM d))",
      kTableWithCastInPartitioning));
  ASSERT_OK(conn.ExecuteFormat(
      "CREATE TABLE $0_p0 PARTITION OF $0 FOR VALUES FROM (1) TO (12)",
      kTableWithCastInPartitioning));

  const auto cache_refresh_rpc_count = ASSERT_RESULT(CacheRefreshRPCCount());
  ASSERT_EQ(cache_refresh_rpc_count, 2);
}

TEST_F(PgCatalogPerfTest, AfterCacheRefreshRPCCountOnInsert) {
  TestAfterCacheRefreshRPCCountOnInsert(/*expected_master_rpc_count=*/ 1);
}

TEST_F_EX(PgCatalogPerfTest,
          AfterCacheRefreshRPCCountOnInsertMinPreload,
          PgCatalogMinPreloadTest) {
  TestAfterCacheRefreshRPCCountOnInsert(/*expected_master_rpc_count=*/ 8);
}

TEST_F(PgCatalogPerfTest, AfterCacheRefreshRPCCountOnSelect) {
  TestAfterCacheRefreshRPCCountOnSelect(/*expected_master_rpc_count=*/ 5);
}

TEST_F_EX(PgCatalogPerfTest,
          AfterCacheRefreshRPCCountOnSelectMinPreload,
          PgCatalogMinPreloadTest) {
  TestAfterCacheRefreshRPCCountOnSelect(/*expected_master_rpc_count=*/ 15);
}

TEST_F(PgCatalogPerfTest, AfterCacheRefreshRPCCountOnSelectWithExtStats) {
  TestAfterCacheRefreshRPCCountOnSelectWithExtStats(/*expected_master_rpc_count=*/ 8);
}

TEST_F_EX(PgCatalogPerfTest,
          AfterCacheRefreshRPCCountOnSelectWithExtStatsPreload,
          PgStatsPreloadTest) {
  TestAfterCacheRefreshRPCCountOnSelectWithExtStats(/*expected_master_rpc_count=*/ 3);
}

TEST_F(PgCatalogPerfTest, AfterCacheRefreshRPCCountOnSelectWithAggregates) {
  TestAfterCacheRefreshRPCCountOnSelectWithAggregates(/*expected_master_rpc_count=*/ 17);
}

TEST_F_EX(PgCatalogPerfTest,
          AfterCacheRefreshRPCCountOnSelectWithAggregatesPreload,
          PgAggregatePreloadTest) {
  TestAfterCacheRefreshRPCCountOnSelectWithAggregates(/*expected_master_rpc_count=*/ 13);
}

TEST_F_EX(PgCatalogPerfTest, PlanRPCCountAfterAnalyzeOfOtherTable, PgInvalMessagesTest) {
  TestPlanRPCCountAfterAnalyzeOfOtherTable();
}

TEST_F_EX(PgCatalogPerfTest,
          PlanRPCCountAfterAnalyzeOfOtherTableStatsPreload,
          PgStatsPreloadInvalMessagesTest) {
  TestPlanRPCCountAfterAnalyzeOfOtherTable();
}

// The test checks number of hits in response cache in case of multiple connections and aggressive
// sys catalog changes. Which causes catalog cache refresh in each established connection.
TEST_F_EX(PgCatalogPerfTest, ResponseCacheEfficiency, PgCatalogWithUnlimitedCachePerfTest) {
  auto conn = ASSERT_RESULT(Connect());
  ASSERT_OK(conn.Execute("CREATE TABLE t (r INT PRIMARY KEY)"));
  auto aux_conn = ASSERT_RESULT(Connect());
  ASSERT_OK(conn.Execute("ALTER TABLE t ADD COLUMN v INT"));
  std::vector<PGConn> conns;
  constexpr size_t kConnectionCount = 20;
  constexpr size_t kAlterTableCount = 10;
  const std::string select_all("SELECT * FROM t");
  for (size_t i = 0; i < kConnectionCount; ++i) {
    conns.push_back(ASSERT_RESULT(Connect()));
    ASSERT_RESULT(conns.back().Fetch(select_all));
  }
  ASSERT_RESULT(aux_conn.Fetch(select_all));
  const auto metrics = ASSERT_RESULT(metrics_->Delta(
      [&conn, &conns] {
        for (size_t i = 0; i < kAlterTableCount; ++i) {
          RETURN_NOT_OK(conn.ExecuteFormat("ALTER TABLE t ADD COLUMN v_$0 INT", i));
          TestThreadHolder holder;
          size_t conn_idx = 0;
          for (auto& c : conns) {
            holder.AddThread([&c, idx = conn_idx, i] {
              ASSERT_OK(c.ExecuteFormat("INSERT INTO t VALUES($0)", idx * 100 + i));
            });
            ++conn_idx;
          }
        }
        return static_cast<Status>(Status::OK());
      }));
  constexpr auto kExpectedRows = kAlterTableCount * kConnectionCount;
  constexpr auto kExpectedColumns = kAlterTableCount + 2;
  ASSERT_OK(conn.FetchMatrix(select_all, kExpectedRows, kExpectedColumns));
  ASSERT_OK(aux_conn.FetchMatrix(select_all, kExpectedRows, kExpectedColumns));
  constexpr size_t kUniqueQueriesPerRefresh = 1;
  constexpr auto kUniqueQueries = kAlterTableCount * kUniqueQueriesPerRefresh;
  constexpr auto kTotalQueries = kConnectionCount * kUniqueQueries;
  ASSERT_EQ(metrics.cache.queries, kTotalQueries);
  ASSERT_EQ(metrics.cache.hits, kTotalQueries - kUniqueQueries);
  ASSERT_LE(metrics.master_read_rpc, 720);
}

TEST_F_EX(PgCatalogPerfTest,
          ResponseCacheEfficiencyInConnectionStart,
          PgCatalogWithUnlimitedCachePerfTest) {
  auto conn = ASSERT_RESULT(Connect());
  auto metrics = ASSERT_RESULT(metrics_->Delta([this] {
    RETURN_NOT_OK(Connect());
    return static_cast<Status>(Status::OK());
  }));
  ASSERT_EQ(metrics.cache.queries, 2);
  ASSERT_EQ(metrics.cache.hits, 2);
}

TEST_F_EX(PgCatalogPerfTest,
          ConnectionAuthCacheServedFromCache,
          PgConnectionAuthCacheTest) {
  // Warm up: ensure the shared catalog version is published and the
  // connection-auth response cache entry is populated.
  ASSERT_RESULT(Connect());
  ASSERT_RESULT(Connect());
  const auto metrics = ASSERT_RESULT(metrics_->Delta([this] {
    RETURN_NOT_OK(Connect());
    return static_cast<Status>(Status::OK());
  }));
  // Two cached batches are served on a warm connection: the general catalog
  // preload (1) plus the connection-auth prefetch (1). The latter is the batch
  // added by this feature; the control test below sees only the former.
  ASSERT_EQ(metrics.cache.queries, 2);
  ASSERT_EQ(metrics.cache.hits, 2);
}

TEST_F_EX(PgCatalogPerfTest,
          ConnectionAuthCacheDisabled,
          PgConnectionAuthCacheDisabledTest) {
  ASSERT_RESULT(Connect());
  ASSERT_RESULT(Connect());
  const auto metrics = ASSERT_RESULT(metrics_->Delta([this] {
    RETURN_NOT_OK(Connect());
    return static_cast<Status>(Status::OK());
  }));
  // Only the general catalog preload (1 cached batch) is served from the
  // response cache on a warm connection; without the connection-auth cache the
  // auth prefetch does not add a batch. Contrast with the +1 batch in the
  // enabled test above.
  ASSERT_EQ(metrics.cache.queries, 1);
  ASSERT_EQ(metrics.cache.hits, 1);
}

class PgCatalogShortRpcDeadlineTest : public PgCatalogWithUnlimitedCachePerfTest {
 protected:
  static constexpr int kRpcDeadlineMs = 2000;
  static constexpr int kPgClientExtraTimeoutMs = 1000;

  void SetUp() override {
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_client_read_write_timeout_ms) = kRpcDeadlineMs;
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_pg_client_extra_timeout_ms) = kPgClientExtraTimeoutMs;
    PgCatalogWithUnlimitedCachePerfTest::SetUp();
  }
};

// Test that the response cache is used even after the RPC deadline has passed.
TEST_F_EX(PgCatalogPerfTest,
          ResponseCacheValidPastReadinessDeadline,
          PgCatalogShortRpcDeadlineTest) {
  // Warm up catalog's response cache.
  ASSERT_RESULT(Connect());

  const auto total_deadline_ms =
      PgCatalogShortRpcDeadlineTest::kRpcDeadlineMs +
      PgCatalogShortRpcDeadlineTest::kPgClientExtraTimeoutMs;
  std::this_thread::sleep_for(std::chrono::milliseconds(
      total_deadline_ms + ReleaseVsDebugVsAsanVsTsan(4000, 8000, 10000, 16000)));

  // Ensure new connections use the response cache.
  auto metrics = ASSERT_RESULT(metrics_->Delta([this] {
    RETURN_NOT_OK(Connect());
    return static_cast<Status>(Status::OK());
  }));
  ASSERT_GT(metrics.cache.queries, 0);
  ASSERT_EQ(metrics.cache.queries, metrics.cache.hits);
}

// The test checks response cache renewing process in case of 'Snapshot too old' error.
// This error is possible in the following situation:
//   - several days ago at time T1 first connection was established to DB
//   - multiple (due to paging) responses for YSQL sys catalog cache were cached on a local tserver
//     by the PgResponseCache. These responses has catalog_read_time equal to T1
//   - later some (but not all) of these responses were discarded from the LRU cache
//     in the PgResponseCache
//   - new connection is establishing to same DB
//   - PgResponseCache provides cached response for initial request with read time T1
//   - PgResponseCache doesn't have cached responses for further requests with read time T1 and
//     send read request to a Master
//   - Master responds with 'Snapshot too old' error on attempt to read at really old read time T1
TEST_F_EX(PgCatalogPerfTest,
          ResponseCacheWithTooOldSnapshot,
          PgCatalogWithStaleResponseCacheTest) {
  auto connector = [this] {
    RETURN_NOT_OK(Connect());
    return static_cast<Status>(Status::OK());
  };

  auto first_connection_cache_metrics = ASSERT_RESULT(metrics_->Delta(connector)).cache;
  ASSERT_EQ(first_connection_cache_metrics.renew_hard, 0);
  ASSERT_EQ(first_connection_cache_metrics.renew_soft, 0);
  ASSERT_EQ(first_connection_cache_metrics.hits, 0);
  ASSERT_EQ(first_connection_cache_metrics.queries, 5);

  std::this_thread::sleep_for(std::chrono::milliseconds(
      2 * FLAGS_pg_cache_response_renew_soft_lifetime_limit_ms));

  auto second_connection_cache_metrics = ASSERT_RESULT(metrics_->Delta(connector)).cache;
  ASSERT_EQ(second_connection_cache_metrics.renew_hard, 0);
  ASSERT_EQ(second_connection_cache_metrics.renew_soft, 1);
  ASSERT_EQ(second_connection_cache_metrics.hits, 1);
  ASSERT_EQ(second_connection_cache_metrics.queries, 7);
}

TEST_F_EX(PgCatalogPerfTest,
          ResponseCacheWithHardRenewTooOldSnapshot,
          PgCatalogWithStaleResponseCacheTest) {
  auto connector = [this] {
    RETURN_NOT_OK(Connect());
    return static_cast<Status>(Status::OK());
  };

  auto first_connection_cache_metrics = ASSERT_RESULT(metrics_->Delta(connector)).cache;
  ASSERT_EQ(first_connection_cache_metrics.renew_hard, 0);
  ASSERT_EQ(first_connection_cache_metrics.renew_soft, 0);
  ASSERT_EQ(first_connection_cache_metrics.hits, 0);
  ASSERT_EQ(first_connection_cache_metrics.queries, 5);

  auto second_connection_cache_metrics = ASSERT_RESULT(metrics_->Delta(connector)).cache;
  ASSERT_EQ(second_connection_cache_metrics.renew_hard, 1);
  ASSERT_EQ(second_connection_cache_metrics.renew_soft, 0);
  ASSERT_EQ(second_connection_cache_metrics.hits, 2);
  ASSERT_EQ(second_connection_cache_metrics.queries, 9);
}

// The test checks that GC keeps response cache memory lower than limit
TEST_F_EX(PgCatalogPerfTest, ResponseCacheMemoryLimit, PgCatalogWithLimitedCachePerfTest) {
  auto conn = ASSERT_RESULT(Connect());
  ASSERT_OK(conn.Execute("CREATE TABLE t(k SERIAL PRIMARY KEY, v INT)"));
  auto aux_conn = ASSERT_RESULT(Connect());
  constexpr size_t kAlterTableCount = 10;
  const auto cache_metrics = ASSERT_RESULT(metrics_->Delta(
      [&conn, &aux_conn] {
        for (size_t i = 0; i < kAlterTableCount; ++i) {
          RETURN_NOT_OK(conn.ExecuteFormat("ALTER TABLE t ADD COLUMN v_$0 INT", i));
          RETURN_NOT_OK(aux_conn.ExecuteFormat("INSERT INTO t(v) VALUES(1)"));
        }
        return static_cast<Status>(Status::OK());
      })).cache;
  ASSERT_GT(cache_metrics.gc_calls, 0);
  ASSERT_GE(cache_metrics.entries_removed_by_gc, cache_metrics.gc_calls);
  auto response_cache_mem_tracker =
      cluster_->mini_tablet_server(0)->server()->mem_tracker()->FindChild("PgResponseCache");
  ASSERT_TRUE(response_cache_mem_tracker);
  const auto peak_consumption = response_cache_mem_tracker->peak_consumption();
  ASSERT_GT(peak_consumption, 0);
  ASSERT_LE(peak_consumption, FLAGS_pg_response_cache_size_bytes);
}

TEST_F(PgCatalogPerfTest, RPCCountAfterDdlFailure) {
  auto rpc_count_for_ddl_success = ASSERT_RESULT(RPCCountAfterCacheRefresh([](PGConn* conn) {
    return conn->Execute("CREATE TABLE mytable1 (id int)");
  }));
  auto rpc_count_for_ddl_failure = ASSERT_RESULT(RPCCountAfterCacheRefresh([](PGConn* conn) {
    RETURN_NOT_OK(conn->Execute("SET yb_test_fail_next_ddl=1"));
    if (conn->Execute("CREATE TABLE mytable (id int)").ok()) {
      return STATUS(RuntimeError, "Expected to fail Ddl");
    }
    return static_cast<Status>(Status::OK());
  }));
  // The failed DDL will trigger a lookup for the catalog version. This will result in a read call
  // to the master.
  ASSERT_EQ(rpc_count_for_ddl_failure, rpc_count_for_ddl_success + 1);
}

// QPM (and any other code requiring plan id calculation) can require looking
// up object names in the catalog. This test makes sure we do not do unnecessary
// calls to get an object name if the object has an invalid OID (e.g., an RTE
// of type RTE_FUNCTION or RTE_RESULT).
//
// The test works by running statements with QPM OFF/ON and making sure
// the RPC counts are the same.
TEST_F(PgCatalogPerfTest, RPCCountQpm) {

  std::vector<std::string> qpmTestQueryVec;

  // The plans for these queries reference objects that have an invalid OID.
  auto qpmQuery = yb::Format(
    "SELECT COUNT(*) FROM GENERATE_SERIES(1, 5) dt(x), $0 WHERE col1=x", qpmTableName1);
  qpmTestQueryVec.push_back(qpmQuery);

  qpmQuery = yb::Format(
    "INSERT INTO $0(col1) SELECT (SELECT MAX(1) FROM $1) AS x FROM $2",
    qpmTableName2, qpmTableName1, qpmTableName1);

  qpmTestQueryVec.push_back(qpmQuery);
  qpmQuery = GetQpmInsertQuery(qpmTableName1, 0);
  qpmTestQueryVec.push_back(qpmQuery);

  // Get a connection and create 2 tables.
  auto conn = ASSERT_RESULT(Connect());
  ASSERT_OK(conn.ExecuteFormat("CREATE TABLE $0 (col1 INT)", qpmTableName1));
  ASSERT_OK(conn.ExecuteFormat("CREATE TABLE $0 (col1 INT)", qpmTableName2));

  // Create statements to set QPM tracking.
  std::vector<std::string> qpmConfigVec(2);
  qpmConfigVec[0] = GetQpmTrackConfig(false);
  qpmConfigVec[1] = GetQpmTrackConfig(true);

  // Process each statement.
  for (const std::string& qpmQueryString : qpmTestQueryVec) {

    // Determine if we have an INSERT or a SELECT.
    bool isSelect;
    if (qpmQueryString.find("INSERT INTO", 0, 11) != std::string::npos)
      isSelect = false;
    else if (qpmQueryString.find("SELECT ", 0, 7) == std::string::npos)
      FAIL() << "Unexpected query : " << qpmQueryString;
    else
      isSelect = true;

    uint64 rpcs[2];
    for (bool qpmEnabled : {false, true}) {

      // Get the RPC stats.
      rpcs[qpmEnabled] = ASSERT_RESULT(RPCCountAfterCacheRefresh([&](PGConn* conn) {
        // Set QPM tracking.
        RETURN_NOT_OK(conn->Execute(qpmConfigVec[qpmEnabled].c_str()));

        // Execute the statement.
        if (!isSelect)
          // No rows returned so invoke Execute.
        RETURN_NOT_OK(conn->Execute(qpmQueryString));
        else
          // Single row/column returned so invoke FetchRow.
        (void) VERIFY_RESULT(conn->FetchRow<int64_t>(qpmQueryString));

        // Return RPC count.
        return static_cast<Status>(Status::OK());
      }));
    }

    // Check that RPC count is the same with QPM OFF/ON.
    ASSERT_EQ(rpcs[0], rpcs[1]) << "RPC check failed for " << qpmQueryString;
  }

  ASSERT_OK(conn.ExecuteFormat("DROP TABLE $0", qpmTableName1));
  ASSERT_OK(conn.ExecuteFormat("DROP TABLE $0", qpmTableName2));
}

TEST_F(PgCatalogPerfTest, RPCCountAfterDmlFailure) {
  auto conn = ASSERT_RESULT(Connect());
  ASSERT_OK(conn.Execute("CREATE TABLE mytable (id INT PRIMARY KEY)"));
  auto rpc_count = ASSERT_RESULT(RPCCountAfterCacheRefresh([](PGConn* conn) {
    if (conn->Execute("INSERT INTO mytable VALUES (1), (1)").ok()) {
      return STATUS(RuntimeError, "Expected to fail Insert due to violation");
    }
    return static_cast<Status>(Status::OK());
  }));
  // We expect 2 reads. One read to lookup the table in pg_class and the other to lookup the
  // pg_catalog_version to check if cache refresh is required.
  ASSERT_EQ(rpc_count, 2);
}

TEST_F(PgCatalogPerfTest, RPCCountAfterConflictError) {
  auto conn1 = ASSERT_RESULT(Connect());
  ASSERT_OK(conn1.Execute("CREATE TABLE mytable (id INT PRIMARY KEY)"));
  ASSERT_OK(conn1.Execute("SET default_transaction_isolation='repeatable read'"));
  ASSERT_OK(conn1.Execute("BEGIN"));
  ASSERT_OK(conn1.Execute("INSERT INTO mytable VALUES (1)"));
  auto rpc_count = ASSERT_RESULT(RPCCountAfterCacheRefresh([&](PGConn* conn) {
    RETURN_NOT_OK(conn->Execute("SET default_transaction_isolation='repeatable read'"));
    RETURN_NOT_OK(conn->Execute("BEGIN"));
    RETURN_NOT_OK(conn->Execute("INSERT INTO mytable VALUES (3)"));
    RETURN_NOT_OK(conn1.Execute("COMMIT"));
    if (conn->Execute("INSERT INTO mytable VALUES (1)").ok()) {
      return STATUS(RuntimeError, "Expected to fail insert with conflict");
    }
    return static_cast<Status>(Status::OK());
  }));
  // The transaction failed due to conflict. This means we would not have checked whether any
  // intervening DDL occurred, so the only read call must be the one to lookup pg_class.
  ASSERT_EQ(rpc_count, 1);
}

TEST_F_EX(PgCatalogPerfTest,
          RPCCountOnStartupAdditionalCatListPreload,
          PgPreloadAdditionalCatListTest) {
  // No failures even there are invalid PG catalog on the flag list.
  const auto rpc_count = ASSERT_RESULT(RPCCountOnStartUp());
  ASSERT_EQ(rpc_count, kFirstConnectionRPCCountAdditionalCatPreload);
}

TEST_F_EX(PgCatalogPerfTest,
          RPCCountOnStartupAdditionalCatTablesPreload,
          PgPreloadAdditionalCatTablesTest) {
  const auto rpc_count = ASSERT_RESULT(RPCCountOnStartUp());
  ASSERT_EQ(rpc_count, kFirstConnectionRPCCountWithAdditionalTables);
}

TEST_F_EX(PgCatalogPerfTest,
          RPCCountOnStartupAdditionalCatBothPreload,
          PgPreloadAdditionalCatBothTest) {
  const auto rpc_count = ASSERT_RESULT(RPCCountOnStartUp());
  ASSERT_EQ(rpc_count, kFirstConnectionRPCCountAdditionalCatPreload);
}

TEST_F_EX(PgCatalogPerfTest,
          RPCCountOnStartupSmallPreload,
          PgSmallPreloadTest) {
  const auto rpc_count = ASSERT_RESULT(RPCCountOnStartUp());
  ASSERT_EQ(rpc_count, kFirstConnectionRPCCountWithSmallPreload);
}

// Test checks that response cache is DB specific.
// First, start up an initial connection and measure the startup RPC count (a).
// Then, create a new database. Create a new connection to this database and
// measure the startup RPC count (b). Both (a) and (b) should be equal to the
// initial startup RPC count, because the second connection can't use the
// cached responses from the first connection. We also check that upon creating
// a subsequent connection to the new database, the startup RPC count is what we
// expect for a second connection.
TEST_F_EX(PgCatalogPerfTest, ResponseCacheIsDBSpecific, PgCatalogWithUnlimitedCachePerfTest) {
  constexpr auto* kDBName = "db1";
  auto rpc_count_checker = [this](const std::string& db_name = {}) -> Status {
    for (auto expected_rpc_count : {kFirstConnectionRPCCountWithAdditionalTables,
                                    kSubsequentConnectionRPCCount}) {
      const auto rpc_count = VERIFY_RESULT(RPCCountOnStartUp(db_name));
      SCHECK_EQ(rpc_count, expected_rpc_count, IllegalState,
          "Unexpected rpc count");
    }
    return Status::OK();
  };
  ASSERT_OK(rpc_count_checker());
  auto conn = ASSERT_RESULT(Connect());
  ASSERT_OK(conn.ExecuteFormat("CREATE DATABASE $0", kDBName));
  ASSERT_OK(rpc_count_checker(kDBName));
}

TEST_F_EX(PgCatalogPerfTest,
          RPCCountOnStartupPredictableMemoryUsage,
          PgPredictableMemoryUsageTest) {
  const auto first_connect_rpc_count = ASSERT_RESULT(RPCCountOnStartUp());
  ASSERT_EQ(first_connect_rpc_count, kFirstConnectionRPCCountNoRelcacheFile);
  const auto subsequent_connect_rpc_count = ASSERT_RESULT(RPCCountOnStartUp());
  ASSERT_EQ(subsequent_connect_rpc_count, kSubsequentConnectionRPCCount);
}

// The test checks that response cache for specific DB is invalidated in case of closure of
// connection with temp tables. Response cache for other DBs is not affected.
TEST_F_EX(
    PgCatalogPerfTest, ResponseCacheInvalidationOnConnectionWithTempTableClosure,
    PgCatalogWithUnlimitedCachePerfTest) {
  constexpr auto* kDBName = "aux_db";

  {
    auto conn = ASSERT_RESULT(Connect());
    ASSERT_OK(conn.ExecuteFormat("CREATE DATABASE $0", kDBName));
    // CREATE DATABASE increments the catalog version for all databases.
    const auto create_db_rpc_count = ASSERT_RESULT(RPCCountOnStartUp());
    ASSERT_EQ(create_db_rpc_count, kFirstConnectionRPCCountWithAdditionalTables);
    auto conn_with_temp_table = ASSERT_RESULT(ConnectToDB(kDBName));
    ASSERT_OK(conn_with_temp_table.Execute("CREATE TEMP TABLE t(k INT PRIMARY KEY)"));
  }
  ASSERT_OK(WaitForAllClientConnectionsClosure(pg_host_port()));
  const auto default_db_connect_rpc_count = ASSERT_RESULT(RPCCountOnStartUp());
  ASSERT_EQ(default_db_connect_rpc_count, kSubsequentConnectionRPCCount);

  for (auto expected_rpc_count : {kFirstConnectionRPCCountWithAdditionalTables,
                                  kSubsequentConnectionRPCCount}) {
    const auto connect_rpc_count = ASSERT_RESULT(RPCCountOnStartUp(kDBName));
    ASSERT_EQ(connect_rpc_count, expected_rpc_count);
  }
}

// The test checks that response cache for specific DB is invalidated in case of discarding temp
// tables. Response cache for other DBs is not affected.
TEST_F_EX(PgCatalogPerfTest,
          ResponseCacheInvalidationOnDiscardTempTables,
          PgCatalogWithUnlimitedCachePerfTest) {
  constexpr auto* kDBName = "aux_db";
  auto conn = ASSERT_RESULT(Connect());
  ASSERT_OK(conn.ExecuteFormat("CREATE DATABASE $0", kDBName));
  // CREATE DATABASE increments the catalog version for all databases.
  const auto create_db_rpc_count = ASSERT_RESULT(RPCCountOnStartUp());
  ASSERT_EQ(create_db_rpc_count, kFirstConnectionRPCCountWithAdditionalTables);

  auto aux_conn = ASSERT_RESULT(ConnectToDB(kDBName));
  ASSERT_OK(aux_conn.Execute("CREATE TEMP TABLE t(k INT PRIMARY KEY)"));

  const auto disable_calls = ASSERT_RESULT(metrics_->Delta([&aux_conn] {
    return aux_conn.Execute("DISCARD ALL");
  })).cache.disable_calls;
  ASSERT_EQ(disable_calls, 1);

  const auto default_db_connect_rpc_count = ASSERT_RESULT(RPCCountOnStartUp());
  ASSERT_EQ(default_db_connect_rpc_count, kSubsequentConnectionRPCCount);

  for (auto expected_rpc_count : {kFirstConnectionRPCCountWithAdditionalTables,
                                  kSubsequentConnectionRPCCount}) {
    const auto connect_rpc_count = ASSERT_RESULT(RPCCountOnStartUp(kDBName));
    ASSERT_EQ(connect_rpc_count, expected_rpc_count);
  }
}

// The test checks that different connections can use same temp table names in case of temp
// namespace reusing when response cache is enabled.
TEST_F_EX(PgCatalogPerfTest,
          SameTempTableCreationWithResponseCache,
          PgCatalogTempNamespaceReuseTest) {
  const auto temp_table_creator = [](PGConn* conn) {
    return conn->Execute("CREATE TEMP TABLE temptest(k INT)");
  };

  int32_t proc_number;
  {
    auto conn = ASSERT_RESULT(Connect());
    proc_number = ASSERT_RESULT(GetProcNumber(conn));
    ASSERT_OK(temp_table_creator(&conn));
    // Trigger catalog version update.
    ASSERT_OK(conn.ExecuteFormat("CREATE TABLE $0(k INT);DROP TABLE $0", "t"));
    // New connection will reload catalog cache and fill response cache with the data.
    // Response data contains info about temporary table.
    auto aux_conn = ASSERT_RESULT(Connect());
    ASSERT_OK(aux_conn.Fetch("SELECT 1"));
  }
  ASSERT_OK(WaitForAllClientConnectionsClosure(pg_host_port()));

  // Freed PGPROC slots go back to the head of the free list, so the next connection normally gets
  // the slot (and the temp namespace) of the closed one. Another backend, such as a background
  // connection, may still take the slot first, so open connections until one gets that slot,
  // keeping the others open so that they don't return their slots to the list.
  std::vector<PGConn> other_conns;
  std::optional<PGConn> reusing_conn;
  while (!reusing_conn) {
    ASSERT_LT(other_conns.size(), kMaxConnections);
    auto aux_conn = ASSERT_RESULT(Connect());
    if (ASSERT_RESULT(GetProcNumber(aux_conn)) == proc_number) {
      reusing_conn.emplace(std::move(aux_conn));
    } else {
      other_conns.push_back(std::move(aux_conn));
    }
  }

  auto& conn = *reusing_conn;
  const auto disable_calls = ASSERT_RESULT(metrics_->Delta([&conn, &temp_table_creator] {
    return temp_table_creator(&conn);
  })).cache.disable_calls;
  // Check that response cache has not been invalidated while temp namespace reusing.
  ASSERT_EQ(disable_calls, 0);
}

TEST_F_EX(PgCatalogPerfTest,
          OnDemandLoadingAfterCatalogCacheRefresh,
          PgCatalogWithUnlimitedCachePerfTest) {
  auto conn = ASSERT_RESULT(Connect());

  {
    auto aux_conn = ASSERT_RESULT(Connect());
    ASSERT_OK(aux_conn.Execute("CREATE TABLE t(k INT PRIMARY KEY)"));
    ASSERT_OK(aux_conn.Execute(
        "CREATE FUNCTION my_func(v int) RETURNS int AS $$ "
        "BEGIN return v; END; $$ LANGUAGE plpgsql"));

    ASSERT_OK(IncrementAllDBCatalogVersions(aux_conn));
  }

  {
    // Fill response cache with fresh catalog data after catalog version increment
    auto aux_conn = ASSERT_RESULT(Connect());
  }

  // Sleep for a while to make a little time gap between read time in response cache and allowed
  // read time due to history cutoff
  std::this_thread::sleep_for(1s);

  {
    // Cutoff catalog history for current time to avoid reading with old read time
    auto tablet = ASSERT_RESULT(
        cluster_->mini_master(0)->master()->catalog_manager()->tablet_peer()->shared_tablet());
    auto* policy = tablet->RetentionPolicy();
    auto cutoff = policy->GetRetentionDirective().history_cutoff;
    cutoff.primary_cutoff_ht = HybridTime::FromMicros(
        implicit_cast<uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(
            std::chrono::system_clock::now().time_since_epoch()).count()));
    policy->UpdateCommittedHistoryCutoff(cutoff);
  }

  // Sleep for a while to make sure that new reads from catalog will use read time
  // after cuttoff bound
  std::this_thread::sleep_for(1s);

  // It is expected that next statement will refresh the cache due to catalog version bumping.
  // All the catalog data will be loaded from the response cache, because it already has data for
  // required catalog version. Also the statement will perform on-demand loading of some cache entry
  // required for usage of `my_func`. On-demand loading must use empty read time.
  // Otherwise statement will fail due to `Snapshot too old` error.
  ASSERT_OK(conn.Execute("INSERT INTO t VALUES (my_func(1))"));
}

TEST_F_EX(PgCatalogPerfTest, ForeignKeyRelcachePreloadTest, PgPreloadAdditionalCatBothTest) {
  auto ddl_conn = ASSERT_RESULT(Connect());
  ASSERT_OK(ddl_conn.Execute("CREATE TABLE primary_table(k INT PRIMARY KEY)"));
  ASSERT_OK(
      ddl_conn.Execute("CREATE TABLE foreign_table(k INT, region INT) PARTITION BY LIST (region)"));
  // Add 10 child tables for the foreign_table
  for (int i = 1; i <= 10; ++i) {
    ASSERT_OK(ddl_conn.ExecuteFormat(
        "CREATE TABLE foreign_table_$0 PARTITION OF foreign_table FOR VALUES IN ($0)", i));
  }
  ASSERT_OK(
      ddl_conn.Execute("ALTER TABLE foreign_table ADD CONSTRAINT fk_foreign_table_primary_table "
                       "FOREIGN KEY (k) REFERENCES primary_table(k)"));
  // Dummy connection to build the relcache init file
  { auto unused_conn = ASSERT_RESULT(Connect()); }

  auto select_conn = ASSERT_RESULT(Connect());

  const auto startup_rpc_count = ASSERT_RESULT(RPCCountOnStartUp());
  ASSERT_EQ(startup_rpc_count, kSubsequentConnectionRPCCount);

  const auto select_rpc_count =
      ASSERT_RESULT(RPCCountAfterCacheRefresh([&](PGConn* conn) -> Status {
        RETURN_NOT_OK(conn->Fetch(
            "SELECT * FROM primary_table JOIN foreign_table ON primary_table.k = foreign_table.k"));
        return Status::OK();
      }));
  // With yb_enable_fkey_catcache turned off, we would see more than 23 RPCs
  // because we have to look up the foreign keys from master.
  ASSERT_EQ(select_rpc_count, 23);
}

// The test checks that sys catalog table prefetching works well in case of login of user with
// non-trivial connection permissions.
TEST_F(PgCatalogPerfTest, RestrictedConnections) {
  constexpr auto kNewUserName = "new_user"sv;
  {
    auto conn = ASSERT_RESULT(Connect());
    ASSERT_OK(conn.ExecuteFormat(
        "CREATE ROLE new_role;"
        "GRANT CONNECT ON DATABASE yugabyte TO new_role;"
        "CREATE ROLE $0 LOGIN;"
        "GRANT new_role TO $0;"
        "REVOKE CONNECT ON DATABASE yugabyte FROM PUBLIC", kNewUserName));
    // Establish new connection to update relcache_file after catalog version change
    conn = ASSERT_RESULT(Connect());
  }

  auto settings = MakeConnSettings();
  // Disable reconnect to speedup failure detection
  settings.connect_timeout = 1;
  settings.user = kNewUserName;
  // Make sure new user with non-trivial connection permissions is able to connect
  ASSERT_OK(PGConnBuilder(settings).Connect());
}

// Covers the master's catalog prefetch admission control. The property that matters is that a
// rejected prefetch is retried by the client: if the rejection reached postgres instead,
// bounding prefetches would turn slow connections into failed ones, which is worse than the
// queueing the bound replaces.
class PgCatalogPrefetchAdmissionTest : public PgMiniTestBase {
 protected:
  void SetUp() override {
    // A prefetch served from the tserver response cache never reaches the master, so there would
    // be nothing to admit or reject.
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_enable_read_request_caching) = false;
    // Auto-analyze bumps the catalog version, which produces prefetches this test does not drive.
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_enable_auto_analyze) = false;
    PgMiniTestBase::SetUp();
    // The tests count master prefetch admissions, and the bootstrap's backend prefetches too.
    ASSERT_OK(WaitForListenNotifyBootstrap());
  }

  size_t NumTabletServers() override {
    return 1;
  }

  [[nodiscard]] const MetricEntity& MasterMetrics() const {
    return *cluster_->mini_master()->master()->metric_entity();
  }

  [[nodiscard]] int64_t Rejections() const {
    auto counter = MasterMetrics().FindOrNull<Counter>(METRIC_ysql_catalog_prefetch_rejections);
    return counter ? counter->value() : 0;
  }

  // Reads admitted as newly starting rather than continuing a prefetch already under way.
  [[nodiscard]] int64_t NewAdmissions() const {
    auto counter = MasterMetrics().FindOrNull<Counter>(
        METRIC_ysql_catalog_prefetch_new_admissions);
    CHECK(counter) << "ysql_catalog_prefetch_new_admissions counter not found";
    return counter->value();
  }

  [[nodiscard]] int64_t InProgress() const {
    auto gauge = MasterMetrics().FindOrNull<AtomicGauge<int64_t>>(
        METRIC_ysql_catalog_prefetches_in_progress);
    // The tests below wait for this to reach zero, so a missing gauge would let them finish
    // without having waited for anything.
    CHECK(gauge) << "ysql_catalog_prefetches_in_progress gauge not found";
    return gauge->value();
  }
};

// A rejected prefetch must be retried rather than failing the connection. Rejection is injected so
// that a single node reproduces it; reaching it through the concurrency limit would need a cluster
// large enough to saturate the master.
TEST_F(PgCatalogPrefetchAdmissionTest, RejectedPrefetchIsRetried) {
  const auto rejections_before = Rejections();
  // One, so the test does not depend on how many requests a prefetch happens to take: a
  // small catalog may fit in a single one, and a probabilistic injection would then reject it or
  // not on the toss of a coin. One is enough -- the retry that follows is admitted, so the
  // connection completes, which is the property under test.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_ysql_catalog_prefetch_rejections_to_inject) = 1;
  // Pin the limit out of the way, so that the only rejections the count below can see are
  // injected ones. The automatic limit follows the core count, which leaves different headroom on
  // different hosts.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_master_max_concurrent_ysql_catalog_prefetches) = 1000;

  auto conn = ASSERT_RESULT(Connect());
  ASSERT_OK(conn.FetchRow<int32_t>("SELECT 1"));

  // The limit is pinned above, so any rejection counted here is an injected one, and the
  // injection count is exact.
  ASSERT_EQ(Rejections(), rejections_before + 1)
      << "the injected rejection did not reach a prefetch, so the retry path was not exercised";
}

// Preloading makes a connection's prefetch a long sequence of paged reads, and admission is per
// read, so with a limit of one that sequence holds the only slot for most of its run. A connection
// arriving meanwhile is rejected over and over on a single retrier -- the case the delay the
// rejection carries exists for. See issue #36187.
class PgCatalogPrefetchSaturationTest : public PgCatalogPrefetchAdmissionTest {
 protected:
  void SetUp() override {
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_catalog_preload_additional_tables) = true;
    PgCatalogPrefetchAdmissionTest::SetUp();
  }
};

TEST_F(PgCatalogPrefetchSaturationTest, RepeatedRejectionsDoNotStallConnections) {
  constexpr size_t kNumConnections = 16;
  // Deliberately loose: the rejection count does not separate the two retry schedules (52 to 75
  // with the hint against 33 to 120 without, across the runs below) and it moves the wrong way,
  // since a faster retry sends more requests to a master that is still full. A threshold tuned to
  // the hinted arm would fail in the unhinted one, the arm this test exists to catch.
  constexpr int64_t kMinRejections = static_cast<int64_t>(kNumConnections);
  // Bounds the symptom from issue #36187 -- an AdminExecutePgsql lost to a 120 s timeout -- rather
  // than being a tuned threshold. Release, 8 runs with the hint: 3.6 s to 6.5 s. Twelve runs with
  // --master_ysql_catalog_prefetch_rejection_delay_ms=0, which restores the old schedule without
  // changing code: eight under 10 s, the rest 33 s, 67 s, 197 s and 525 s. Whether a connection
  // keeps losing the only slot is a race, so the unhinted schedule trips this in 2 runs of 12.
  constexpr int64_t kDeadlineMs = 120000;

  ANNOTATE_UNPROTECTED_WRITE(FLAGS_master_max_concurrent_ysql_catalog_prefetches) = 1;

  const auto rejections_before = Rejections();
  const auto admissions_before = NewAdmissions();
  const auto start = MonoTime::Now();
  TestThreadHolder threads;
  for (size_t i = 0; i < kNumConnections; ++i) {
    threads.AddThreadFunctor([this] {
      auto conn = ASSERT_RESULT(Connect());
      ASSERT_OK(conn.FetchRow<int32_t>("SELECT 1"));
    });
  }
  threads.JoinAll();
  const auto elapsed = MonoTime::Now() - start;

  // One opening read per connection reaches admission whatever the retry schedule does, so this
  // holds in both arms and confirms the elapsed time below measures 16 contended prefetches.
  // Not pinned by OnlyTheFirstReadOfAConnectionCountsAsNew, which runs without the preloading
  // this fixture turns on and so sees a different request sequence.
  ASSERT_EQ(NewAdmissions() - admissions_before, static_cast<int64_t>(kNumConnections))
      << "expected one new admission per connection: fewer means a connection prefetched without "
         "passing through admission, more means a later preload request was counted as new, and "
         "either way the limit was not what the timing below measured";
  ASSERT_GE(Rejections() - rejections_before, kMinRejections)
      << "the limit did not stay saturated, so neither retry schedule was exercised";
  ASSERT_LT(elapsed.ToMilliseconds(), kDeadlineMs)
      << kNumConnections << " connections took " << elapsed
      << ", the cost of a rejection the client has no delay to pace by";
}

// The limit itself must not break connections, and admissions must be released once a read
// finishes -- a leaked slot would reject every prefetch from then on.
TEST_F(PgCatalogPrefetchAdmissionTest, ConcurrentPrefetchesAreAdmittedAndReleased) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_master_max_concurrent_ysql_catalog_prefetches) = 1;

  constexpr size_t kNumConnections = 5;
  TestThreadHolder threads;
  for (size_t i = 0; i < kNumConnections; ++i) {
    threads.AddThreadFunctor([this] {
      auto conn = ASSERT_RESULT(Connect());
      ASSERT_OK(conn.FetchRow<int32_t>("SELECT 1"));
    });
  }
  threads.JoinAll();

  ASSERT_OK(LoggedWaitFor(
      [this] { return InProgress() == 0; }, 30s, "prefetch admissions released"));
}

// A connection start is several separately keyed requests, and only the first of them is work
// the master has not already committed to. The later ones open without paging state, so without
// the continuation flag the master would count each as a new prefetch and could shed a connection
// that had already paid for the large catalog read. Counted rather than raced: reaching the
// difference through the concurrency limit would need a cluster large enough to saturate the
// master, while the count is categorical -- one per connection, not one per request.
TEST_F(PgCatalogPrefetchAdmissionTest, OnlyTheFirstReadOfAConnectionCountsAsNew) {
  // Out of the way, so nothing here is rejected and every read reaches the count below.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_master_max_concurrent_ysql_catalog_prefetches) = 1000;

  const auto before = NewAdmissions();
  {
    auto conn = ASSERT_RESULT(Connect());
    ASSERT_OK(conn.FetchRow<int32_t>("SELECT 1"));
  }
  const auto admitted_as_new = NewAdmissions() - before;

  ASSERT_EQ(admitted_as_new, 1)
      << "a connection start should open one prefetch, not " << admitted_as_new
      << "; every read after the first continues work the master has already admitted";
}

// A prefetch that is under way keeps the whole limit available to it, while one that is starting
// gets only a share. With the share set to zero the floor still has to admit new prefetches, or a
// connection could never begin and the limit would be a deadlock rather than a bound.
TEST_F(PgCatalogPrefetchAdmissionTest, NewPrefetchShareHasAFloor) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_master_max_concurrent_ysql_catalog_prefetches) = 4;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_master_new_ysql_catalog_prefetch_percent) = 0;

  auto conn = ASSERT_RESULT(Connect());
  ASSERT_OK(conn.FetchRow<int32_t>("SELECT 1"));

  ASSERT_OK(LoggedWaitFor(
      [this] { return InProgress() == 0; }, 30s, "prefetch admissions released"));
}

// Covers the DDL-side half of prefetch pacing: a session that has just bumped the catalog
// version waits for the master to work through the prefetches that bump caused, so that a script
// running DDLs back to back does not stack wave on wave.
class PgDdlPrefetchPacingTest : public PgMiniTestBase {
 protected:
  size_t NumTabletServers() override {
    return 1;
  }

  Status SetPrefetchLoad(master::YsqlCatalogPrefetchLoadPB load) {
    return SetSharedPrefetchLoad(*cluster_, load);
  }

  // Elapsed time of a DDL that bumps the catalog version.
  Result<MonoDelta> TimeDdl(PGConn* conn, const std::string& table_name) {
    const auto start = MonoTime::Now();
    RETURN_NOT_OK(conn->ExecuteFormat("CREATE TABLE $0 (k INT)", table_name));
    return MonoTime::Now() - start;
  }

  // A session waits only for a bump it made itself, so the first DDL of a connection never waits.
  // Running one here arms the session for the DDLs the test then measures, and absorbs the one-off
  // costs of the first CREATE TABLE on a fresh cluster, which would otherwise land in the baseline.
  Status ArmSession(PGConn* conn, const std::string& table_name) {
    return conn->ExecuteFormat("CREATE TABLE $0 (k INT)", table_name);
  }
};

TEST_F(PgDdlPrefetchPacingTest, DdlWaitsWhileMasterIsBusyPrefetching) {
  constexpr int kWaitMs = 3000;
  auto conn = ASSERT_RESULT(Connect());
  ASSERT_OK(conn.ExecuteFormat(
      "SET yb_ddl_wait_for_master_prefetch_drain_ms = $0", kWaitMs));

  ASSERT_OK(SetPrefetchLoad(master::YSQL_CATALOG_PREFETCH_LOAD_LOW));
  ASSERT_OK(ArmSession(&conn, "t_warmup"));

  // With the master reporting low load the DDL must not wait at all, although the session is armed
  // and so is eligible to.
  const auto unpaced = ASSERT_RESULT(TimeDdl(&conn, "t_low"));

  // With the master reporting busy the DDL must wait, and must give up at the configured bound
  // rather than blocking forever on a level that never falls.
  ASSERT_OK(SetPrefetchLoad(master::YSQL_CATALOG_PREFETCH_LOAD_BUSY));
  const auto paced = ASSERT_RESULT(TimeDdl(&conn, "t_busy"));

  // Compared against the unpaced run rather than against the clock: what a DDL costs on its own
  // varies with the machine, but the wait it adds does not.
  const auto added_ms = (paced - unpaced).ToMilliseconds();
  ASSERT_GE(added_ms, kWaitMs * 0.8)
      << "a DDL did not wait although the master reported busy prefetch load"
      << " (unpaced " << unpaced << ", paced " << paced << ")";
  ASSERT_LT(paced.ToMilliseconds(), kWaitMs * 10)
      << "a DDL waited far past its configured bound";

  // Super busy means the leader is turning away prefetches already under way, which earns twice
  // the budget. The level never falls here, so each wait runs to its bound and the two bounds are
  // what separate the runs.
  ASSERT_OK(SetPrefetchLoad(master::YSQL_CATALOG_PREFETCH_LOAD_SUPER_BUSY));
  const auto super_paced = ASSERT_RESULT(TimeDdl(&conn, "t_super_busy"));

  const auto super_added_ms = (super_paced - unpaced).ToMilliseconds();
  ASSERT_GE(super_added_ms, kWaitMs * 1.6)
      << "a super busy leader did not earn the doubled wait"
      << " (busy added " << added_ms << "ms, super busy added " << super_added_ms << "ms)";
}

// The wait is opt out: set to zero a DDL must not pay for it however loaded the master is.
TEST_F(PgDdlPrefetchPacingTest, DdlDoesNotWaitWhenDisabled) {
  ASSERT_OK(SetPrefetchLoad(master::YSQL_CATALOG_PREFETCH_LOAD_SUPER_BUSY));

  auto conn = ASSERT_RESULT(Connect());
  ASSERT_OK(conn.Execute("SET yb_ddl_wait_for_master_prefetch_drain_ms = 0"));
  ASSERT_OK(ArmSession(&conn, "t_disabled_warmup"));
  const auto elapsed = ASSERT_RESULT(TimeDdl(&conn, "t_disabled"));
  // Deliberately loose: this guards against the wait running when it is switched off, not against
  // a DDL being slow for its own reasons.
  ASSERT_LT(elapsed.ToMilliseconds(), 10000)
      << "a DDL waited although yb_ddl_wait_for_master_prefetch_drain_ms is 0";
}

// A DDL run from a function body bumps the version like any other, so it waits like any other.
// Worth pinning: the wait hangs off the utility hook, and a nested statement reaches that hook with
// a different context than a DDL the client sent directly.
TEST_F(PgDdlPrefetchPacingTest, DdlInsideFunctionWaits) {
  constexpr int kWaitMs = 3000;
  auto conn = ASSERT_RESULT(Connect());
  ASSERT_OK(conn.ExecuteFormat(
      "SET yb_ddl_wait_for_master_prefetch_drain_ms = $0", kWaitMs));
  ASSERT_OK(conn.Execute(
      "CREATE FUNCTION make_table(name TEXT) RETURNS void LANGUAGE plpgsql AS $$ "
      "BEGIN EXECUTE 'CREATE TABLE ' || name || ' (k INT)'; END $$"));

  ASSERT_OK(SetPrefetchLoad(master::YSQL_CATALOG_PREFETCH_LOAD_LOW));
  ASSERT_OK(ArmSession(&conn, "t_fn_warmup"));
  const auto start_low = MonoTime::Now();
  ASSERT_RESULT(conn.Fetch("SELECT make_table('t_fn_low')"));
  const auto unpaced = MonoTime::Now() - start_low;

  ASSERT_OK(SetPrefetchLoad(master::YSQL_CATALOG_PREFETCH_LOAD_BUSY));
  const auto start_busy = MonoTime::Now();
  ASSERT_RESULT(conn.Fetch("SELECT make_table('t_fn_busy')"));
  const auto paced = MonoTime::Now() - start_busy;

  ASSERT_GE((paced - unpaced).ToMilliseconds(), kWaitMs * 0.8)
      << "a DDL run from a function body did not wait although the master reported busy"
      << " (unpaced " << unpaced << ", paced " << paced << ")";
}

// The wait has to be interruptible. It runs at statement start, where statement_timeout is armed
// and CHECK_FOR_INTERRUPTS does something; in the commit path it ran under HOLD_INTERRUPTS, where
// a cancel and a timeout were both inert for the length of the wait.
TEST_F(PgDdlPrefetchPacingTest, StatementTimeoutInterruptsTheWait) {
  constexpr int kWaitMs = 60000;
  constexpr int kTimeoutMs = 2000;
  auto conn = ASSERT_RESULT(Connect());
  ASSERT_OK(conn.ExecuteFormat(
      "SET yb_ddl_wait_for_master_prefetch_drain_ms = $0", kWaitMs));
  ASSERT_OK(SetPrefetchLoad(master::YSQL_CATALOG_PREFETCH_LOAD_SUPER_BUSY));
  // Arms the session while nothing is pending, so this one does not wait.
  ASSERT_OK(ArmSession(&conn, "t_timeout_warmup"));

  ASSERT_OK(conn.ExecuteFormat("SET statement_timeout = $0", kTimeoutMs));
  const auto start = MonoTime::Now();
  const auto status = conn.Execute("CREATE TABLE t_timeout (k INT)");
  const auto elapsed = MonoTime::Now() - start;

  ASSERT_NOK_PG_ERROR_CODE(status, YBPgErrorCode::YB_PG_QUERY_CANCELED);
  // The level never falls, so without the timeout this would run to twice kWaitMs.
  ASSERT_LT(elapsed.ToMilliseconds(), kTimeoutMs * 10)
      << "statement_timeout did not interrupt the wait (took " << elapsed << ")";
}

// A connection starting while the master leader is busy reads the catalog at the version this
// node already has cached, instead of asking the leader for a fresh copy, and catches up to the
// current version before it runs anything.
class PgStaleCatalogPrefetchTest : public PgCatalogPerfTestBase {
 protected:
  void SetUp() override {
    // Make the prefetch page. pggate reads in rounds while any operation still returns paging
    // state, each round is cached under its own key, and only the last of them publishes the
    // version this node holds. Without paging a prefetch is a single round and that distinction
    // is never exercised.
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_catalog_prefetch_row_limit) = 64;
    PgCatalogPerfTestBase::SetUp();
  }

  Configuration GetConfig() const override { return kConfigStalePrefetch; }

  size_t NumTabletServers() override { return 1; }

  Status SetPrefetchLoad(master::YsqlCatalogPrefetchLoadPB load) {
    return SetSharedPrefetchLoad(*cluster_, load);
  }

  // A connection that reports its first attempt. PGConn::Connect otherwise retries until its
  // deadline, which hides a startup that failed and came up on a rerun -- the very thing a test
  // of a connection's own startup is looking for.
  Result<PGConn> ConnectOnce() const {
    auto settings = MakeConnSettings();
    settings.should_stop = [] { return true; };
    return PGConnBuilder(settings).Connect();
  }

  // Whether the tserver has learned this database's catalog version and so has a slot to
  // record a prefetch into. Keyed by oid rather than by connection, because what this answers
  // is whether it is yet worth connecting at all.
  Result<bool> HasSharedMemorySlot(uint32_t db_oid) {
    auto* ts = cluster_->mini_tablet_server(0)->server();
    tserver::GetTserverCatalogVersionInfoRequestPB req;
    tserver::GetTserverCatalogVersionInfoResponsePB resp;
    req.set_db_oid(db_oid);
    RETURN_NOT_OK(ts->get_ysql_db_oid_to_cat_version_info_map(req, &resp));
    return resp.entries_size() == 1;
  }

  // The catalog version this node has a cached prefetch for, as the tserver recorded it when the
  // fill completed. This is what a starting backend reads to decide which older version to ask
  // for.
  Result<uint64_t> RecordedCatalogVersion(PGConn* conn) {
    const auto db_oid = VERIFY_RESULT(conn->FetchRow<PGOid>(
        "SELECT oid FROM pg_database WHERE datname = current_database()"));
    auto* ts = cluster_->mini_tablet_server(0)->server();
    tserver::GetTserverCatalogVersionInfoRequestPB req;
    tserver::GetTserverCatalogVersionInfoResponsePB resp;
    req.set_db_oid(db_oid);
    RETURN_NOT_OK(ts->get_ysql_db_oid_to_cat_version_info_map(req, &resp));
    SCHECK_EQ(resp.entries_size(), 1, IllegalState, "no shared memory slot for this database");
    return ts->shared_object()->ysql_db_last_prefetched_catalog_version(
        resp.entries(0).shm_index());
  }

  // The pg_response_cache_queries counter, which rises when a backend's prefetch reaches the
  // cache. A test that starts a filling connection on another thread waits for it to rise: a
  // backend still starting up has not registered its fill yet, and the connection that is meant
  // to be sent away would start one of its own instead.
  [[nodiscard]] int64_t ResponseCacheQueries() const {
    auto counter = cluster_->mini_tablet_server(0)->server()->metric_entity()
        ->FindOrNull<Counter>(METRIC_pg_response_cache_queries);
    return counter ? counter->value() : 0;
  }

  [[nodiscard]] int64_t ResponseCacheSendAways() const {
    auto counter = cluster_->mini_tablet_server(0)->server()->metric_entity()
        ->FindOrNull<Counter>(METRIC_pg_response_cache_send_aways);
    return counter ? counter->value() : 0;
  }

  Result<uint64_t> CurrentCatalogVersion(PGConn* conn) {
    return conn->FetchRow<PGUint64>(
        "SELECT current_version FROM pg_yb_catalog_version WHERE db_oid = "
        "(SELECT oid FROM pg_database WHERE datname = current_database())");
  }

  // Opens one connection and returns the change in every MetricCounters field across it. The
  // cases here read master_read_rpc, for how much of the catalog came from the master leader,
  // and cache.lookup_only_hits and cache.lookup_only_misses, for whether the connection asked
  // the response cache for an older catalog version and whether it got one. The caller sets up
  // what that connection finds -- a cached prefetch on this node, and a catalog that has since
  // moved past it -- and names a table created after the cached version in visible_table.
  Result<MetricCounters> MetricsForNewConnection(const std::string& visible_table) {
    std::optional<PGConn> conn;
    auto delta = VERIFY_RESULT(metrics_->Delta([this, &conn]() -> Status {
      conn = VERIFY_RESULT(Connect());
      return static_cast<Status>(Status::OK());
    }));
    // Run after the measurement, since this query's own catalog reads are large enough to hide
    // the difference being measured. Reading a table created after the cached version is what
    // shows the catch-up left the connection on the current catalog rather than the older one.
    RETURN_NOT_OK(conn->FetchMatrix(Format("SELECT * FROM $0", visible_table), 0, 1));
    return delta;
  }
};

// A connection reads the cached version while the master leader is busy, and fetches the
// catalog from the leader while it is idle. Asserted on the cache counters rather than on a
// margin in master reads, so the difference is categorical rather than a threshold: no lookups
// served from cache in the idle case, against one per paging round -- around 60 with the row
// limit this fixture sets -- in the busy one.
TEST_F(PgStaleCatalogPrefetchTest, BusyLeaderIsNotAskedForAFreshCatalog) {
  auto conn = ASSERT_RESULT(Connect());
  // Moves the catalog version past whatever this connection's own prefetch cached.
  ASSERT_OK(conn.Execute("CREATE TABLE t_seed (k INT)"));

  ASSERT_OK(SetPrefetchLoad(master::YSQL_CATALOG_PREFETCH_LOAD_LOW));
  ASSERT_OK(conn.Execute("CREATE TABLE t_low (k INT)"));
  // An idle leader makes this connection fetch the catalog from it, so every paging round is
  // cached at the current version and that version is published. It is what the busy connection
  // below reads.
  const auto low = ASSERT_RESULT(MetricsForNewConnection("t_low"));

  // Same shape of work, with the leader reporting that it is shedding prefetches.
  ASSERT_OK(SetPrefetchLoad(master::YSQL_CATALOG_PREFETCH_LOAD_BUSY));
  ASSERT_OK(conn.Execute("CREATE TABLE t_busy (k INT)"));
  const auto busy = ASSERT_RESULT(MetricsForNewConnection("t_busy"));

  // Both connections came up and saw the table created after the cached version, so the catalog
  // they ended on was current either way. What differs is where they got it.
  LOG(INFO) << "new connection: low reads=" << low.master_read_rpc
            << " stale_hits=" << low.cache.lookup_only_hits
            << " | busy reads=" << busy.master_read_rpc
            << " stale_hits=" << busy.cache.lookup_only_hits;

  // An idle leader is what keeps the cached version moving, so a connection does not look for
  // an older one.
  ASSERT_EQ(low.cache.lookup_only_hits, 0)
      << "a connection read an older catalog version although the leader was idle";

  // A busy one is served out of what this node already held.
  ASSERT_GT(busy.cache.lookup_only_hits, 0)
      << "a connection starting against a busy leader still fetched the catalog from it";
  // Pinned rather than bounded, so a seventh shows up here rather than as a slower connection on
  // a loaded cluster. The six are: the read before authentication, which carries pg_authid,
  // pg_database, pg_yb_catalog_version and pg_yb_logical_client_version in one request and never
  // takes the stale path itself; the pg_yb_catalog_version row read to pick a version to prefetch
  // at; and the four ApplySetting scans of pg_db_role_setting in process_settings, which reach the
  // leader because applying the messages had to stop the prefetcher first.
  constexpr size_t kStalePathMasterReads = 6;
  ASSERT_EQ(busy.master_read_rpc, kStalePathMasterReads)
      << "a connection on the stale path changed how much it reads from the leader";
}

// Catching up from the cached version needs every invalidation message between it and the current
// one. When the gap outruns the queue that holds them, the connection has to be turned away
// before it asks the response cache for anything: it would otherwise read the older version and
// then need a full refresh to reach the current one, which is the cost reading the cached
// version is there to save.
//
// The queue size has to be set before the cluster starts: a backend reads it as a gflag of the
// postgres process, which is set from the environment the tserver hands that process at startup,
// so writing it mid-test would reach only the tserver.
class PgNarrowMessageQueueCatalogPrefetchTest : public PgStaleCatalogPrefetchTest {
 protected:
  static constexpr uint32_t kMessageQueueSize = 1;

  void SetUp() override {
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_max_invalidation_message_queue_size) = kMessageQueueSize;
    PgStaleCatalogPrefetchTest::SetUp();
  }
};

TEST_F(PgNarrowMessageQueueCatalogPrefetchTest, FallsBackWhenTheGapOutrunsTheMessageQueue) {
  auto conn = ASSERT_RESULT(Connect());
  ASSERT_OK(conn.Execute("CREATE TABLE t_seed (k INT)"));

  // An idle leader makes this connection fetch the catalog from it, which is what leaves this
  // node holding a cached prefetch for the gap below to be measured from.
  ASSERT_OK(SetPrefetchLoad(master::YSQL_CATALOG_PREFETCH_LOAD_LOW));
  { auto warm = ASSERT_RESULT(Connect()); }

  ASSERT_OK(SetPrefetchLoad(master::YSQL_CATALOG_PREFETCH_LOAD_BUSY));
  for (uint32_t i = 0; i != kMessageQueueSize + 1; ++i) {
    ASSERT_OK(conn.ExecuteFormat("CREATE TABLE t_gap_$0 (k INT)", i));
  }

  const auto recorded = ASSERT_RESULT(RecordedCatalogVersion(&conn));
  const auto current = ASSERT_RESULT(CurrentCatalogVersion(&conn));
  LOG(INFO) << "recorded=" << recorded << " current=" << current;
  ASSERT_GT(current - recorded, kMessageQueueSize)
      << "the gap is not wider than the message queue, so this test proves nothing";

  const auto metrics = ASSERT_RESULT(MetricsForNewConnection(
      Format("t_gap_$0", kMessageQueueSize)));

  ASSERT_EQ(metrics.cache.lookup_only_hits, 0)
      << "the connection started from an older catalog version it had no way to bridge";
  // A miss would mean the lookup happened and found nothing, which is a different fallback.
  ASSERT_EQ(metrics.cache.lookup_only_misses, 0)
      << "the connection asked the response cache for an older catalog version although the gap "
         "was already too wide to bridge";
}

// What a starting backend reads to pick the older version. A full prefetch is what advances it,
// so it should follow the catalog as connections come and go, and never run ahead of it.
TEST_F(PgStaleCatalogPrefetchTest, RecordedVersionFollowsTheCatalog) {
  auto conn = ASSERT_RESULT(Connect());
  ASSERT_OK(SetPrefetchLoad(master::YSQL_CATALOG_PREFETCH_LOAD_LOW));

  uint64_t previous = 0;
  for (int i = 0; i != 3; ++i) {
    ASSERT_OK(conn.ExecuteFormat("CREATE TABLE t_track_$0 (k INT)", i));
    // A connection at the new version is what caches a prefetch there.
    auto fresh = ASSERT_RESULT(Connect());

    const auto current = ASSERT_RESULT(CurrentCatalogVersion(&conn));
    const auto recorded = ASSERT_RESULT(RecordedCatalogVersion(&conn));
    LOG(INFO) << "after DDL " << i << ": catalog=" << current << " recorded=" << recorded;

    ASSERT_GT(recorded, previous) << "the recorded version did not move after a DDL and a "
                                  << "connection that prefetched at the new version";
    ASSERT_LE(recorded, current) << "this node reports holding a prefetch for a catalog version "
                                 << "that does not exist yet";
    previous = recorded;
  }
}

// The node-level counter an operator reads to see how many connections avoided the leader. Unlike
// the response cache metrics it counts connections rather than requests, so it has to move by
// exactly one.
TEST_F(PgStaleCatalogPrefetchTest, ConnectionCounterMovesByOne) {
  auto conn = ASSERT_RESULT(Connect());
  ASSERT_OK(conn.Execute("CREATE TABLE t_counted_seed (k INT)"));
  ASSERT_OK(SetPrefetchLoad(master::YSQL_CATALOG_PREFETCH_LOAD_BUSY));
  ASSERT_OK(conn.Execute("CREATE TABLE t_counted (k INT)"));

  const auto host_port = pg_host_port();
  const auto before = ASSERT_RESULT(FetchPgMetricCount(host_port, "StaleCatalogPrefetch"));

  {
    auto fresh = ASSERT_RESULT(Connect());
    // The counter reaches the endpoint when a backend finishes a statement, so one has to run.
    ASSERT_OK(fresh.FetchMatrix("SELECT * FROM t_counted", 0, 1));
  }

  const auto after = ASSERT_RESULT(FetchPgMetricCount(host_port, "StaleCatalogPrefetch"));
  LOG(INFO) << "StaleCatalogPrefetch: before=" << before << " after=" << after;
  ASSERT_EQ(after - before, 1)
      << "one connection that started from the cached version should move the counter by one";
}

// The cached entry can be evicted between the version being published and a connection asking
// for it. The connection has to notice and fetch the catalog properly rather than fail.
TEST_F(PgStaleCatalogPrefetchTest, FallsBackWhenTheCachedEntryIsGone) {
  auto conn = ASSERT_RESULT(Connect());
  ASSERT_OK(conn.Execute("CREATE TABLE t_seed (k INT)"));
  ASSERT_OK(SetPrefetchLoad(master::YSQL_CATALOG_PREFETCH_LOAD_BUSY));
  ASSERT_OK(conn.Execute("CREATE TABLE t_gone (k INT)"));

  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_pg_response_cache_force_lookup_only_miss) = true;
  const auto metrics = ASSERT_RESULT(MetricsForNewConnection("t_gone"));

  ASSERT_EQ(metrics.cache.lookup_only_hits, 0) << "the entry was supposed to be missing";
  ASSERT_GT(metrics.cache.lookup_only_misses, 0)
      << "the connection did not look for an older catalog version at all";
}

// A prefetch is several separately keyed requests, and the relcache is built from the first of
// them. So a miss on a later one arrives after the connection already holds relations built from
// the older version, and the retry has to start from a clean relcache: YBLoadRelations expects no
// alterable entry for a relation it is about to build.
TEST_F(PgStaleCatalogPrefetchTest, FallsBackAfterTheRelcacheIsBuiltFromTheOlderVersion) {
  auto conn = ASSERT_RESULT(Connect());
  ASSERT_OK(conn.Execute("CREATE TABLE t_seed (k INT)"));
  ASSERT_OK(SetPrefetchLoad(master::YSQL_CATALOG_PREFETCH_LOAD_BUSY));
  ASSERT_OK(conn.Execute("CREATE TABLE t_partial (k INT)"));

  ANNOTATE_UNPROTECTED_WRITE(
      FLAGS_TEST_pg_response_cache_force_lookup_only_miss_on_final_request) = true;
  const auto metrics = ASSERT_RESULT(MetricsForNewConnection("t_partial"));

  ASSERT_GT(metrics.cache.lookup_only_hits, 0)
      << "the requests before the last one were supposed to be served from cache";
  ASSERT_GT(metrics.cache.lookup_only_misses, 0) << "the last request was supposed to miss";
}

// A full catalog cache refresh caches the same large requests a connection start does, but never
// the small last one. Recording its version would advertise a prefetch that no connection can be
// served from: every one of them would read the large requests back and then miss.
TEST_F(PgStaleCatalogPrefetchTest, ARefreshDoesNotRecordAVersion) {
  auto conn = ASSERT_RESULT(Connect());
  auto other = ASSERT_RESULT(Connect());
  // Without invalidation messages this session cannot bridge a version gap, so the first
  // statement after a DDL elsewhere rebuilds its whole catalog cache through YBPreloadRelCache.
  ASSERT_OK(conn.Execute("SET yb_enable_invalidation_messages = off"));

  // Read through a connection that is not the one refreshing, so measuring does not itself
  // trigger the refresh being measured.
  const auto before = ASSERT_RESULT(RecordedCatalogVersion(&other));
  const auto delta = ASSERT_RESULT(metrics_->Delta([&conn, &other]() -> Status {
    RETURN_NOT_OK(other.Execute("CREATE TABLE t_refresh (k INT)"));
    return ResultToStatus(conn.FetchMatrix("SELECT * FROM t_refresh", 0, 1));
  }));
  const auto after = ASSERT_RESULT(RecordedCatalogVersion(&other));

  ASSERT_GT(delta.cache.queries, 0) << "nothing prefetched, so the refresh under test never ran";
  ASSERT_EQ(before, after)
      << "a refresh recorded a version it had not cached a whole connection start for";
}

// Keeps a connection start's claim past the round that completes its prefetch, and lifts it at
// the end of the scope. Not for the sake of later tests -- YBTest holds a FlagSaver and restores
// every gflag after each one -- but for the rest of this test, whose probe connections run after
// the holder and must see claims ending normally.
class ClaimKeptPastCompletion {
 public:
  ClaimKeptPastCompletion() { Set(true); }

  ~ClaimKeptPastCompletion() { Set(false); }

  ClaimKeptPastCompletion(const ClaimKeptPastCompletion&) = delete;
  ClaimKeptPastCompletion& operator=(const ClaimKeptPastCompletion&) = delete;

 private:
  static void Set(bool kept) {
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_pg_response_cache_keep_claim_past_completion) = kept;
  }
};

// Holds every response cache fill open until the test lets it go. A paused fill is what makes a
// connection arriving behind it find a fill already under way, and pausing rather than sleeping
// means the window ends when the test has seen what it was waiting for, not when a timer runs
// out. A connection that is sent away never fills, so it completes while the pause is on -- that
// it completes at all is the proof it did not wait for the fill.
class PausedFills {
 public:
  PausedFills() { Set(true); }

  ~PausedFills() { Resume(); }

  // Static, so a thread that releases the pause does not hold a reference to this object and
  // cannot outlive it. The flag is the state; this class only bounds it to a scope.
  static void Resume() { Set(false); }

  PausedFills(const PausedFills&) = delete;
  PausedFills& operator=(const PausedFills&) = delete;

 private:
  static void Set(bool paused) {
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_pg_response_cache_pause_fill) = paused;
  }
};

// The filling connection and the one that follows it want the same entry, so queueing behind the
// fill is what would otherwise happen. The second is sent away instead and reads the version this
// node holds.
//
// The leader is pinned at LOW. A connection first checks whether the leader is busy, and asks to
// be sent away only if that check says it is not. So if the leader looked busy, this connection
// would read the older version right then, and the test would prove nothing about a connection
// being sent away from a fill in flight.
//
// Pinned rather than left to the master, because the master derives the load from the prefetches
// it has in flight, and this test holds one open on purpose. On a small enough machine that one
// prefetch is already enough to read as BUSY.
TEST_F(PgStaleCatalogPrefetchTest, DefersToAFillAlreadyUnderWay) {
  auto conn = ASSERT_RESULT(Connect());
  ASSERT_OK(conn.Execute("CREATE TABLE t_defer (k INT)"));
  ASSERT_OK(SetPrefetchLoad(master::YSQL_CATALOG_PREFETCH_LOAD_LOW));
  ASSERT_OK(LoggedWaitFor([this, &conn]() -> Result<bool> {
    return VERIFY_RESULT(RecordedCatalogVersion(&conn)) != 0;
  }, 60s, "a version for a deferred connection to fall back to"));

  // Moves the catalog on, so a connection starting now needs entries this node does not hold.
  // ALTER rather than CREATE TABLE: a plain CREATE increments the catalog version only when
  // yb_always_increment_catalog_version_on_ddl is on, which is the default here but not on every
  // release branch, while ALTER TABLE increments either way.
  ASSERT_OK(conn.Execute("ALTER TABLE t_defer ADD COLUMN v INT"));

  const auto queries_before = ResponseCacheQueries();
  // After the thread holder, so it is destroyed first: an assertion that returns early has to
  // lift the pause before JoinAll waits on a filler that is still blocked in it, or the test
  // hangs instead of reporting the failure.
  TestThreadHolder threads;
  PausedFills paused;
  threads.AddThreadFunctor([this] {
    auto filler = ASSERT_RESULT(Connect());
    ASSERT_OK(filler.FetchRow<int32_t>("SELECT 1"));
  });
  ASSERT_OK(LoggedWaitFor([this, queries_before]() -> Result<bool> {
    return ResponseCacheQueries() > queries_before;
  }, 60s, "the filling connection to reach the response cache"));

  // The fill is still held, so this connection comes up only by not waiting for it.
  const auto delta = ASSERT_RESULT(metrics_->Delta([this]() -> Status {
    auto deferred = VERIFY_RESULT(Connect());
    return ResultToStatus(deferred.FetchRow<int32_t>("SELECT 1"));
  }));

  paused.Resume();
  threads.JoinAll();

  ASSERT_GT(delta.cache.send_aways, 0)
      << "the connection queued behind the fill rather than being sent away from it";
  ASSERT_GT(delta.cache.lookup_only_hits, 0)
      << "the connection was sent away but did not read the version this node already held";
}

// Fails the rounds of a connection start's prefetch that the cache gives a setter, as a snapshot
// too old, which is how PG falls through its cached starters to the one that reads without the
// cache. Falling through without this needs three catalog reads to run out of snapshot in turn.
class CachedPrefetchFailing {
 public:
  CachedPrefetchFailing() { Set(true); }

  ~CachedPrefetchFailing() { Stop(); }

  // Lets caching rounds through again, so a connection arriving later prefetches as it otherwise
  // would. Static, for the reason PausedFills gives.
  static void Stop() { Set(false); }

  CachedPrefetchFailing(const CachedPrefetchFailing&) = delete;
  CachedPrefetchFailing& operator=(const CachedPrefetchFailing&) = delete;

 private:
  static void Set(bool failing) {
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_fail_cached_connection_prefetch) = failing;
  }
};

// Holds every round of a connection start's prefetch that carries no caching info, so another
// connection can arrive while one of them is in flight.
class UncachedRoundsPaused {
 public:
  UncachedRoundsPaused() { Set(true); }

  ~UncachedRoundsPaused() { Resume(); }

  // Static, for the reason PausedFills gives.
  static void Resume() { Set(false); }

  UncachedRoundsPaused(const UncachedRoundsPaused&) = delete;
  UncachedRoundsPaused& operator=(const UncachedRoundsPaused&) = delete;

 private:
  static void Set(bool paused) {
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_pause_uncached_connection_prefetch) = paused;
  }
};

// A connection start that falls through to the starter reading without the cache keeps its claim
// on the database for that whole read. Those rounds carry no caching info, so until
// part_of_connection_prefetch moved to the perform options there was nothing on them to say they
// belonged to a prefetch: the first of them dropped the claim, and a connection arriving during
// the catalog read that followed read the whole catalog itself rather than being sent away.
//
// The leader is pinned at LOW for the reason DefersToAFillAlreadyUnderWay gives.
TEST_F(PgStaleCatalogPrefetchTest, AnUncachedPrefetchKeepsItsClaim) {
  auto conn = ASSERT_RESULT(Connect());
  ASSERT_OK(conn.Execute("CREATE TABLE t_uncached (k INT)"));
  ASSERT_OK(SetPrefetchLoad(master::YSQL_CATALOG_PREFETCH_LOAD_LOW));
  ASSERT_OK(LoggedWaitFor([this, &conn]() -> Result<bool> {
    return VERIFY_RESULT(RecordedCatalogVersion(&conn)) != 0;
  }, 60s, "a version for the sent-away connection to fall back to"));

  // Moves the catalog on, so the connections below need entries this node does not hold.
  ASSERT_OK(conn.Execute("ALTER TABLE t_uncached ADD COLUMN v INT"));

  StringWaiterLogSink paused("Pausing due to flag TEST_pause_uncached_connection_prefetch");
  // Both after the thread holder, so they are destroyed first: an assertion that returns early
  // has to lift the pause before JoinAll waits on a connection still held in it.
  TestThreadHolder threads;
  CachedPrefetchFailing failing;
  UncachedRoundsPaused held;
  threads.AddThreadFunctor([this] {
    auto uncached = ASSERT_RESULT(Connect());
    ASSERT_OK(uncached.FetchRow<int32_t>("SELECT 1"));
  });
  ASSERT_OK(paused.WaitFor(60s));
  CachedPrefetchFailing::Stop();

  // The uncached read is in flight and still holds the claim, so this connection is sent away
  // from it and reads the version this node already holds.
  const auto delta = ASSERT_RESULT(metrics_->Delta([this]() -> Status {
    auto deferred = VERIFY_RESULT(Connect());
    return ResultToStatus(deferred.FetchRow<int32_t>("SELECT 1"));
  }));

  UncachedRoundsPaused::Resume();
  threads.JoinAll();

  ASSERT_GT(delta.cache.send_aways, 0)
      << "the connection reading without the cache dropped its claim, so the next connection "
      << "read the whole catalog itself instead of being sent away";
  ASSERT_GT(delta.cache.lookup_only_hits, 0)
      << "the connection was sent away but did not read the version this node already held";
}

// The other half: a connection start that read without the cache has to end its claim when its
// last round runs out of paging state. No setter runs for those rounds, so pg_client_session
// ends the claim from FlushDone instead. Without that the database stays counted for as long as
// the connection sits idle, and every later connection start on it is sent away to an older
// version with nothing filling at all.
//
// 1. Record a version for the connections below to ask about, and move the catalog on.
// 2. Fail every caching round, so a connection start falls through to the uncached read, and
//    let that read finish.
// 3. Leave that connection open and idle. SELECT 1 is answered inside PG and sends nothing, so
//    nothing of its own reaches the reset in DoPerform.
// 4. A connection arriving now must be answered rather than sent away.
//
// The leader is pinned at LOW for the reason DefersToAFillAlreadyUnderWay gives.
TEST_F(PgStaleCatalogPrefetchTest, AnUncachedPrefetchEndsItsClaim) {
  // Step 1
  auto conn = ASSERT_RESULT(Connect());
  ASSERT_OK(conn.Execute("CREATE TABLE t_uncached_end (k INT)"));
  ASSERT_OK(SetPrefetchLoad(master::YSQL_CATALOG_PREFETCH_LOAD_LOW));
  ASSERT_OK(LoggedWaitFor([this, &conn]() -> Result<bool> {
    return VERIFY_RESULT(RecordedCatalogVersion(&conn)) != 0;
  }, 60s, "a version for the next connection to ask about"));
  ASSERT_OK(conn.Execute("ALTER TABLE t_uncached_end ADD COLUMN v INT"));

  // Steps 2 and 3. The uncached read caches nothing, so it records no version and the connection
  // in step 4 still wants entries this node does not hold.
  std::optional<PGConn> idle;
  {
    CachedPrefetchFailing failing;
    idle = ASSERT_RESULT(Connect());
    ASSERT_OK(idle->FetchRow<int32_t>("SELECT 1"));
  }

  // Step 4. Retried for the reason AnOrdinaryRequestEndsAClaimNoRoundEnded gives: a fill of
  // someone else's can be in flight for a moment and send one away legitimately, while a claim
  // that outlived its prefetch sends every one of these away until the idle session ends.
  ASSERT_OK(LoggedWaitFor([this]() -> Result<bool> {
    const auto delta = VERIFY_RESULT(metrics_->Delta([this]() -> Status {
      auto later = VERIFY_RESULT(Connect());
      return ResultToStatus(later.FetchRow<int32_t>("SELECT 1"));
    }));
    return delta.cache.send_away_asks > 0 && delta.cache.send_aways == 0;
  }, 60s, "a connection that asked to be answered rather than sent away"));
}

// Only the opening round of a prefetch asks to be sent away. A connection start pages through
// many rounds, and if the ask rode on all of them a fill starting part-way through would send
// the connection away having already fetched most of a catalog, which it would then throw away
// and fetch again. Nothing is filling here, so the connection asks, fills, and the count of asks
// is the whole assertion: one, not one per round.
TEST_F(PgStaleCatalogPrefetchTest, OnlyTheOpeningRoundAsksToBeSentAway) {
  auto conn = ASSERT_RESULT(Connect());
  ASSERT_OK(conn.Execute("CREATE TABLE t_ask (k INT)"));
  ASSERT_OK(SetPrefetchLoad(master::YSQL_CATALOG_PREFETCH_LOAD_LOW));
  ASSERT_OK(LoggedWaitFor([this, &conn]() -> Result<bool> {
    return VERIFY_RESULT(RecordedCatalogVersion(&conn)) != 0;
  }, 60s, "a version for the next connection to fall back to"));

  // Moves the catalog on, so the connection below needs entries this node does not hold and
  // prefetches them itself rather than reading everything from the cache.
  ASSERT_OK(conn.Execute("ALTER TABLE t_ask ADD COLUMN v INT"));

  const auto delta = ASSERT_RESULT(metrics_->Delta([this]() -> Status {
    auto fresh = VERIFY_RESULT(Connect());
    return ResultToStatus(fresh.FetchRow<int32_t>("SELECT 1"));
  }));

  ASSERT_GT(delta.cache.queries, 1)
      << "the connection start did not page, so this proves nothing about later rounds";
  ASSERT_EQ(delta.cache.send_aways, 0)
      << "nothing was filling this database, so nothing should have been sent away";
  ASSERT_EQ(delta.cache.send_away_asks, 1)
      << "a connection start must ask once, on the opening round of its prefetch, rather than "
      << "on every round";
}

// A connection start whose completing round never reaches the cache leaves its claim with no
// round to end it -- what a preload list covering that request's tables leaves behind. The only
// thing that ends it then is the session's next request that is not part of a prefetch, which
// DoPerform resets the slot on. Without that reset the database would stay counted busy for the
// life of the connection, and every later connection would be sent to the older version with
// nothing filling at all.
TEST_F(PgStaleCatalogPrefetchTest, AnOrdinaryRequestEndsAClaimNoRoundEnded) {
  auto conn = ASSERT_RESULT(Connect());
  ASSERT_OK(conn.Execute("CREATE TABLE t_unended (k INT)"));
  ASSERT_OK(SetPrefetchLoad(master::YSQL_CATALOG_PREFETCH_LOAD_LOW));
  ASSERT_OK(LoggedWaitFor([this, &conn]() -> Result<bool> {
    return VERIFY_RESULT(RecordedCatalogVersion(&conn)) != 0;
  }, 60s, "a version for the next connection to ask about"));

  ASSERT_OK(conn.Execute("ALTER TABLE t_unended ADD COLUMN v INT"));

  // The holder's prefetch fills and takes its session's claim, and no round of it ends that
  // claim. Its first ordinary query is what has to.
  std::optional<PGConn> holder;
  {
    ClaimKeptPastCompletion kept;
    holder = ASSERT_RESULT(Connect());
    // Reads a table, so a Perform actually reaches the tserver. SELECT 1 is answered inside PG
    // and sends nothing, so it would never reach the reset this test is about.
    ASSERT_OK(holder->FetchRow<PGUint64>("SELECT count(*) FROM t_unended"));
  }

  // Moves the catalog again. The holder's prefetch recorded the version it read, so without
  // this the next connection wants exactly that entry, hits it, and never reaches the ask.
  ASSERT_OK(conn.Execute("ALTER TABLE t_unended ADD COLUMN v2 INT"));

  // Nothing of the holder's is filling now, so a connection that asks has to be answered rather
  // than sent away. Retried because a fill of someone else's -- the refresh the DDL above makes
  // on a live backend -- can be in flight for a moment and send one away legitimately. A claim
  // that outlived its prefetch is not a moment: it would send every one of these away until the
  // holder's session ended, so the wait is what tells the two apart.
  ASSERT_OK(LoggedWaitFor([this]() -> Result<bool> {
    const auto delta = VERIFY_RESULT(metrics_->Delta([this]() -> Status {
      auto later = VERIFY_RESULT(Connect());
      return ResultToStatus(later.FetchRow<int32_t>("SELECT 1"));
    }));
    return delta.cache.send_away_asks > 0 && delta.cache.send_aways == 0;
  }, 60s, "a connection that asked to be answered rather than sent away"));
}

// A run of DDLs gives each connection a version of its own, so the entry one wants is not the
// entry another is filling and they cannot be merged by key. The two are still reading the same
// database's catalog, so a connection that finds any fill under way for its database reads the
// version this node holds rather than adding a second whole-catalog read to the leader's load.
TEST_F(PgStaleCatalogPrefetchTest, DefersAcrossVersionsToAFillAlreadyUnderWay) {
  auto conn = ASSERT_RESULT(Connect());
  ASSERT_OK(conn.Execute("CREATE TABLE t_fan (k INT)"));
  // An idle leader, for the reason DefersToAFillAlreadyUnderWay gives.
  ASSERT_OK(SetPrefetchLoad(master::YSQL_CATALOG_PREFETCH_LOAD_LOW));
  ASSERT_OK(LoggedWaitFor([this, &conn]() -> Result<bool> {
    return VERIFY_RESULT(RecordedCatalogVersion(&conn)) != 0;
  }, 60s, "a version for a deferred connection to fall back to"));

  ASSERT_OK(conn.Execute("ALTER TABLE t_fan ADD COLUMN v1 INT"));

  const auto queries_before = ResponseCacheQueries();
  // After the thread holder, so it is destroyed first: an assertion that returns early has to
  // lift the pause before JoinAll waits on a filler that is still blocked in it, or the test
  // hangs instead of reporting the failure.
  TestThreadHolder threads;
  PausedFills paused;
  threads.AddThreadFunctor([this] {
    auto filler = ASSERT_RESULT(Connect());
    ASSERT_OK(filler.FetchRow<int32_t>("SELECT 1"));
  });
  ASSERT_OK(LoggedWaitFor([this, queries_before]() -> Result<bool> {
    return ResponseCacheQueries() > queries_before;
  }, 60s, "the filling connection to reach the response cache"));

  // Moves the catalog again, so the next connection wants entries under keys of its own and
  // collides with nothing the filling connection holds.
  ASSERT_OK(conn.Execute("ALTER TABLE t_fan ADD COLUMN v2 INT"));

  // The fill is still held, so this connection comes up only by not waiting for it.
  const auto delta = ASSERT_RESULT(metrics_->Delta([this]() -> Status {
    auto deferred = VERIFY_RESULT(Connect());
    return ResultToStatus(deferred.FetchRow<int32_t>("SELECT 1"));
  }));

  paused.Resume();
  threads.JoinAll();

  ASSERT_GT(delta.cache.send_aways, 0)
      << "a connection on its own version read the catalog alongside the fill already running";
  ASSERT_GT(delta.cache.lookup_only_hits, 0)
      << "the connection was sent away but did not read the version this node already held";
}

// CheckMyDatabase decides whether a connection is allowed at all -- datallowconn, CONNECT
// privilege, connection limit -- and never revisits it. Those decisions have to be made on the
// current catalog, not on the older version the connection read, or a revocation landing inside
// the gap would admit a session it should have refused for that session's whole life.
TEST_F(PgStaleCatalogPrefetchTest, ConnectionChecksSeeARevocationInsideTheGap) {
  auto conn = ASSERT_RESULT(Connect());
  ASSERT_OK(conn.Execute("CREATE DATABASE d_revoked"));
  // Leaves this node holding a prefetch cached at d_revoked's current version. The fill can
  // land before the tserver has heard of this database and so before there is a slot to record
  // into; the version is held until the slot arrives, so wait for the slot and the record
  // together rather than ordering the connection behind the slot.
  const auto db_oid = ASSERT_RESULT(conn.FetchRow<PGOid>(
      "SELECT oid FROM pg_database WHERE datname = 'd_revoked'"));
  {
    auto warm = ASSERT_RESULT(ConnectToDB("d_revoked"));
    ASSERT_OK(LoggedWaitFor([this, &warm, db_oid]() -> Result<bool> {
      // RecordedCatalogVersion fails outright when there is no slot, which would end the wait
      // instead of polling through the window this is here to cover.
      if (!VERIFY_RESULT(HasSharedMemorySlot(db_oid))) {
        return false;
      }
      return VERIFY_RESULT(RecordedCatalogVersion(&warm)) != 0;
    }, 60s, "d_revoked's prefetch to be recorded"));
  }

  ASSERT_OK(SetPrefetchLoad(master::YSQL_CATALOG_PREFETCH_LOAD_BUSY));
  // Shared catalog, so this moves d_revoked's version too and opens the gap.
  ASSERT_OK(conn.Execute("ALTER DATABASE d_revoked WITH ALLOW_CONNECTIONS false"));

  Status connect_status;
  const auto delta = ASSERT_RESULT(metrics_->Delta([this, &connect_status]() -> Status {
    connect_status = ResultToStatus(ConnectToDB("d_revoked"));
    return static_cast<Status>(Status::OK());
  }));

  ASSERT_NOK(connect_status);
  ASSERT_STR_CONTAINS(connect_status.ToString(), "not currently accepting connections");
  // Without this the test would pass just as well with the feature switched off.
  ASSERT_GT(delta.cache.lookup_only_hits, 0)
      << "the connection did not read the older catalog version, so this test proves nothing";
}

// The messages are there but hold something this release cannot apply, so the refresh that would
// carry the connection to the current version could not be a cheap one. Reading the older version
// buys nothing then, and the connection has to come up by the ordinary route.
//
// The GUC has to be in the postgres config rather than SET on a session, because the only place
// it matters is a connection's own startup, before that connection can run anything.
class PgUnbridgeableCatalogPrefetchTest : public PgStaleCatalogPrefetchTest {
 protected:
  void SetUp() override {
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_pg_conf_csv) =
        "yb_test_fail_stale_catalog_message_check=true";
    PgStaleCatalogPrefetchTest::SetUp();
  }
};

TEST_F(PgUnbridgeableCatalogPrefetchTest, FallsBackWhenTheMessagesCannotBeApplied) {
  auto conn = ASSERT_RESULT(Connect());
  ASSERT_OK(conn.Execute("CREATE TABLE t_seed (k INT)"));
  ASSERT_OK(SetPrefetchLoad(master::YSQL_CATALOG_PREFETCH_LOAD_BUSY));
  ASSERT_OK(conn.Execute("CREATE TABLE t_unbridged (k INT)"));

  const auto metrics = ASSERT_RESULT(MetricsForNewConnection("t_unbridged"));

  ASSERT_EQ(metrics.cache.lookup_only_hits, 0)
      << "the connection started from an older catalog version it had no way to leave";
  // A miss would mean the lookup happened and found nothing, which is a different fallback.
  ASSERT_EQ(metrics.cache.lookup_only_misses, 0)
      << "the connection asked the response cache for an older catalog version although the "
         "messages that would carry it forward were already known to be unusable";
  // The leader is shedding and the older read was refused, so asking to be sent away buys
  // nothing: a send-away does no more than try that read again.
  ASSERT_EQ(metrics.cache.send_away_asks, 0)
      << "the connection asked to be sent away although the only thing it could be sent to is "
         "the read that had just been refused";
}

// A connection sent away from a fill cannot always use the older version it is sent to: this
// fixture makes the messages that would carry it forward unusable. It has to come up anyway, by
// queueing behind the fill as it would have without the ask. The tserver answers Incomplete to
// send it away, and raising that status instead of retrying would fail a connection the full
// prefetch would have served.
TEST_F(PgUnbridgeableCatalogPrefetchTest, ComesUpWhenSentAwayWithNoUsableOlderVersion) {
  auto conn = ASSERT_RESULT(Connect());
  ASSERT_OK(conn.Execute("CREATE TABLE t_unusable (k INT)"));
  ASSERT_OK(SetPrefetchLoad(master::YSQL_CATALOG_PREFETCH_LOAD_LOW));
  ASSERT_OK(LoggedWaitFor([this, &conn]() -> Result<bool> {
    return VERIFY_RESULT(RecordedCatalogVersion(&conn)) != 0;
  }, 60s, "a version for the sent-away connection to be sent to"));

  ASSERT_OK(conn.Execute("ALTER TABLE t_unusable ADD COLUMN v INT"));

  const auto queries_before = ResponseCacheQueries();
  const auto send_aways_before = ResponseCacheSendAways();
  // After the thread holder, for the reason DefersToAFillAlreadyUnderWay gives.
  TestThreadHolder threads;
  PausedFills paused;
  threads.AddThreadFunctor([this] {
    auto filler = ASSERT_RESULT(Connect());
    ASSERT_OK(filler.FetchRow<int32_t>("SELECT 1"));
  });
  ASSERT_OK(LoggedWaitFor([this, queries_before]() -> Result<bool> {
    return ResponseCacheQueries() > queries_before;
  }, 60s, "the filling connection to reach the response cache"));

  // Unlike the tests above, this connection has no older version it can use, so it reruns and
  // queues behind the fill -- which has to be let go for it to come up at all. Not before the
  // send-away, though: releasing earlier would let the fill finish before the connection ever
  // met it, and the test would prove nothing. Released whatever the wait returns, so a failure
  // here reports itself rather than hanging the connection below.
  threads.AddThreadFunctor([this, send_aways_before] {
    const auto sent_away = LoggedWaitFor([this, send_aways_before]() -> Result<bool> {
      return ResponseCacheSendAways() > send_aways_before;
    }, 60s, "the connection to be sent away from the fill");
    PausedFills::Resume();
    ASSERT_OK(sent_away);
  });

  // ConnectOnce, so a first attempt that raised the send-away as an error is reported here
  // rather than repaired by a retry.
  Status connect_status;
  const auto delta = ASSERT_RESULT(metrics_->Delta([this, &connect_status]() -> Status {
    connect_status = ResultToStatus(ConnectOnce());
    return static_cast<Status>(Status::OK());
  }));

  threads.JoinAll();

  ASSERT_TRUE(connect_status.ok())
      << "a connection sent away from a fill, with no older version it could use, failed instead "
      << "of queueing behind that fill: " << connect_status;
  ASSERT_GT(delta.cache.send_aways, 0)
      << "the connection was never sent away, so this test proves nothing";
  ASSERT_EQ(delta.cache.lookup_only_hits, 0)
      << "the connection read an older version although the messages were known to be unusable";
}

// The switch an operator turns off to stop a node reading older catalog versions. Set here as
// the tserver gflag, which is how an operator reaches it; pg_wrapper writes it through to the
// GUC that the backend reads during its own startup.
class PgStaleCatalogPrefetchDisabledTest : public PgStaleCatalogPrefetchTest {
 protected:
  void SetUp() override {
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_yb_enable_stale_catalog_prefetch) = false;
    PgStaleCatalogPrefetchTest::SetUp();
  }
};

// The switch covers the send-away as well as the outright older read. Both go through the one
// test of it in YbStaleCatalogPrefetchLooksPossible, so ReadsNothingOlderWhenTurnedOff would
// catch that test being deleted outright. What it cannot reach is this state: it pins the leader
// busy, where no connection asks to be sent away whatever the switch says. Only an idle leader
// gets an ask as far as the tserver, so only here can the ask be seen to stop.
TEST_F(PgStaleCatalogPrefetchDisabledTest, AsksForNoSendAwayWhenTurnedOff) {
  auto conn = ASSERT_RESULT(Connect());
  ASSERT_OK(conn.Execute("CREATE TABLE t_ask_seed (k INT)"));
  ASSERT_OK(SetPrefetchLoad(master::YSQL_CATALOG_PREFETCH_LOAD_LOW));
  ASSERT_OK(LoggedWaitFor([this, &conn]() -> Result<bool> {
    return VERIFY_RESULT(RecordedCatalogVersion(&conn)) != 0;
  }, 60s, "a version the connection below could have been sent away to"));

  // Moves the catalog on, so the connection below prefetches rather than reading everything
  // from the cache -- with the switch on, this is the connection that would ask. ALTER rather
  // than CREATE, which increments the version only where
  // yb_always_increment_catalog_version_on_ddl is on.
  ASSERT_OK(conn.Execute("ALTER TABLE t_ask_seed ADD COLUMN v INT"));
  // One column, since MetricsForNewConnection reads it back expecting exactly that.
  ASSERT_OK(conn.Execute("CREATE TABLE t_no_ask (k INT)"));

  const auto metrics = ASSERT_RESULT(MetricsForNewConnection("t_no_ask"));

  ASSERT_GT(metrics.cache.queries, 1)
      << "the connection start did not prefetch, so it would not have asked either way";
  // Asks, not send-aways: both send-away counters sit behind the same field on the request,
  // so once no connection asks, no connection can be sent away either.
  ASSERT_EQ(metrics.cache.send_away_asks, 0)
      << "a connection asked to be sent away although the switch is off";
}

TEST_F(PgStaleCatalogPrefetchDisabledTest, ReadsNothingOlderWhenTurnedOff) {
  auto conn = ASSERT_RESULT(Connect());
  ASSERT_OK(conn.Execute("CREATE TABLE t_seed (k INT)"));

  // Leaves this node holding a cached prefetch, exactly as the enabled case does, so what is
  // being measured is the flag and not the absence of anything to read.
  ASSERT_OK(SetPrefetchLoad(master::YSQL_CATALOG_PREFETCH_LOAD_LOW));
  { auto warm = ASSERT_RESULT(Connect()); }

  ASSERT_OK(SetPrefetchLoad(master::YSQL_CATALOG_PREFETCH_LOAD_BUSY));
  ASSERT_OK(conn.Execute("CREATE TABLE t_off (k INT)"));
  ASSERT_GT(ASSERT_RESULT(RecordedCatalogVersion(&conn)), 0)
      << "nothing was cached for this connection to have read, so this test proves nothing";

  const auto metrics = ASSERT_RESULT(MetricsForNewConnection("t_off"));

  ASSERT_EQ(metrics.cache.lookup_only_hits, 0)
      << "a connection read an older catalog version although the switch is off";
  ASSERT_EQ(metrics.cache.lookup_only_misses, 0)
      << "a connection asked the response cache for an older catalog version although the "
         "switch is off";
}

} // namespace yb::pgwrapper
