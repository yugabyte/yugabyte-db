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

// YSQL major version upgrade from 2026.1.4.0, with rollback and finalize.

#include <map>
#include <set>
#include <string>
#include <vector>

#include "yb/integration-tests/upgrade-tests/ysql_major_upgrade_test_base.h"

#include "yb/rocksdb/env.h"
#include "yb/rocksdb/util/testutil.h"

#include "yb/tserver/tserver_service.pb.h"

#include "yb/util/backoff_waiter.h"
#include "yb/util/env.h"
#include "yb/util/path_util.h"

#include "yb/yql/pgwrapper/libpq_utils.h"

using namespace std::literals;

namespace yb {

namespace {

constexpr auto kFlag = "ysql_yb_enable_prefix_columns_bloom_filter";
constexpr auto kSetting = "yb_enable_prefix_columns_bloom_filter";
constexpr auto kPrefixFilter = "DocKeyPrefixFilter";

} // namespace

class YsqlMajorUpgradeBloomFilterPrefixTest : public YsqlMajorUpgradeTestBase {
 public:
  void SetUpOptions(ExternalMiniClusterOptions& opts) override {
    YsqlMajorUpgradeTestBase::SetUpOptions(opts);
    // Automatic compactions would rewrite SST files that the test checks.
    AddUnDefOkAndSetFlag(
        opts.extra_tserver_flags, "rocksdb_level0_file_num_compaction_trigger", "-1");
  }

 protected:
  // Also adds these rows to the model.
  Status WriteRows(std::optional<size_t> ts_id, int first, int count,
                   const std::vector<std::string>& tables) {
    auto conn = VERIFY_RESULT(CreateConnToTs(ts_id));
    for (const auto& table : tables) {
      RETURN_NOT_OK(conn.ExecuteFormat(
          "INSERT INTO $0 SELECT i % 7, i % 11, i, i * 10 FROM generate_series($1, $2) i",
          table, first, first + count - 1));
      for (int i = first; i != first + count; ++i) {
        model_[table][i] = Format("$0, $1, $2, $3", i % 7, i % 11, i, i * 10);
      }
      // The caller flushes after each call, so SST files of all kinds have some of these rows.
      for (int i : {first, first + count / 2, first + count - 1}) {
        lookup_keys_[table].push_back(i);
      }
    }
    return Status::OK();
  }

  Status FlushAll() {
    // Otherwise rows can still be in the intents DB, which has no bloom filters.
    RETURN_NOT_OK(cluster_->WaitForAllIntentsApplied(60s * kTimeMultiplier));
    for (size_t i = 0; i != cluster_->num_tablet_servers(); ++i) {
      RETURN_NOT_OK(cluster_->FlushTabletsOnSingleTServer(i, {}));
    }
    return Status::OK();
  }

  // The bloom filter name of every regular DB SST file in the tservers' data directories, by path.
  Result<std::map<std::string, std::string>> FileFilters() {
    std::map<std::string, std::string> result;
    auto* env = Env::Default();
    for (size_t i = 0; i != cluster_->num_tablet_servers(); ++i) {
      for (const auto& dir : cluster_->tablet_server(i)->GetDataDirs()) {
        const auto rocksdb_dir = JoinPathSegments(dir, "data", "rocksdb");
        if (!env->FileExists(rocksdb_dir)) {
          continue;
        }
        for (const auto& table_dir : VERIFY_RESULT(env->GetChildren(rocksdb_dir))) {
          const auto table_path = JoinPathSegments(rocksdb_dir, table_dir);
          if (!table_dir.starts_with("table-") || !env->DirExists(table_path)) {
            continue;
          }
          for (const auto& tablet_dir : VERIFY_RESULT(env->GetChildren(table_path))) {
            // The regular DB's directory; its intents DB is in tablet-<id>.intents.
            if (!tablet_dir.starts_with("tablet-") || tablet_dir.ends_with(".intents") ||
                tablet_dir.find(".snapshots") != std::string::npos) {
              continue;
            }
            const auto tablet_path = JoinPathSegments(table_path, tablet_dir);
            if (!env->DirExists(tablet_path)) {
              continue;
            }
            for (const auto& file : VERIFY_RESULT(env->GetChildren(tablet_path))) {
              if (!file.ends_with(".sst")) {
                continue;
              }
              const auto path = JoinPathSegments(tablet_path, file);
              auto info = VERIFY_RESULT(
                  rocksdb::test::ReadSstFilterInfo(rocksdb::Env::Default(), path));
              result[path] = info.filter_policy_name;
            }
          }
        }
      }
    }
    return result;
  }

  Status CheckNoPrefixFilterFile(const std::string& when) {
    for (const auto& [path, filter] : VERIFY_RESULT(FileFilters())) {
      SCHECK(filter.find(kPrefixFilter) == std::string::npos, IllegalState,
             Format("$0: $1 has $2", when, path, filter));
    }
    return Status::OK();
  }

  // The SST files present before the upgrade are present, with their bloom filter names.
  Status CheckFilesKept(const std::map<std::string, std::string>& before,
                        const std::string& when) {
    const auto now = VERIFY_RESULT(FileFilters());
    for (const auto& [path, filter] : before) {
      auto it = now.find(path);
      SCHECK(it != now.end(), IllegalState, Format("$0: $1 is gone", when, path));
      SCHECK_EQ(it->second, filter, IllegalState, Format("$0: $1", when, path));
    }
    return Status::OK();
  }

  // The number of follower reads of the table that the tserver has served.
  Result<int64_t> FollowerReads(size_t ts_id, const std::string& table) {
    int64_t result = 0;
    auto* ts = cluster_->tablet_server(ts_id);
    auto tablets = VERIFY_RESULT(cluster_->ListTablets(ts));
    for (const auto& status : tablets.status_and_schema()) {
      if (status.tablet_status().table_name() == table) {
        result += VERIFY_RESULT(ts->GetMetric<int64_t>(
            "tablet", status.tablet_status().tablet_id().c_str(),
            "consistent_prefix_read_requests", "value"));
      }
    }
    return result;
  }

  // Uses follower reads, so each tserver reads its own replicas.
  Status CheckReads(size_t ts_id, const std::string& when) {
    auto conn = VERIFY_RESULT(CreateConnToTs(ts_id));
    RETURN_NOT_OK(conn.Execute("SET yb_read_from_followers = true"));
    RETURN_NOT_OK(conn.Execute("SET yb_follower_read_staleness_ms = 2000"));
    for (const auto& [table, rows] : model_) {
      std::string expected_rows;
      for (const auto& [_, row] : rows) {
        expected_rows += (expected_rows.empty() ? "" : "\n") + row;
      }
      // Follower reads are stale, so they can miss the last writes at first.
      std::string read;
      const auto wait_status = WaitFor([&conn, &table, &read, &expected_rows]() -> Result<bool> {
        RETURN_NOT_OK(conn.Execute("START TRANSACTION READ ONLY"));
        read = VERIFY_RESULT(conn.FetchAllAsString(
            Format("SELECT k1, k2, k3, v FROM $0 ORDER BY k3", table), ", ", "\n"));
        RETURN_NOT_OK(conn.Execute("COMMIT"));
        return read == expected_rows;
      }, 30s * kTimeMultiplier, Format("$0: table $1 through tserver $2", when, table, ts_id));
      if (!wait_status.ok()) {
        LOG(WARNING) << "Last read rows:\n" << read << "\nExpected rows:\n" << expected_rows;
        return wait_status;
      }
      // Point lookups of rows of every WriteRows() call, and of an absent row. Full scans don't
      // check bloom filters.
      auto keys = lookup_keys_[table];
      keys.push_back(999999);
      const auto follower_reads = VERIFY_RESULT(FollowerReads(ts_id, table));
      RETURN_NOT_OK(conn.Execute("START TRANSACTION READ ONLY"));
      for (int i : keys) {
        auto row = VERIFY_RESULT(conn.FetchAllAsString(Format(
            "SELECT k1, k2, k3, v FROM $0 WHERE k1 = $1 AND k2 = $2 AND k3 = $3", table, i % 7,
            i % 11, i)));
        const auto expected = Format("$0, $1, $2, $3", i % 7, i % 11, i, i * 10);
        SCHECK_EQ(row, rows.contains(i) ? expected : "", IllegalState,
                  Format("$0: lookup of $1 in $2 through tserver $3", when, i, table, ts_id));
      }
      SCHECK_GE(VERIFY_RESULT(FollowerReads(ts_id, table)) - follower_reads,
                static_cast<int64_t>(keys.size()), IllegalState,
                Format("$0: lookups in $1 were not follower reads on tserver $2", when, table,
                       ts_id));
      // Only reads of a read-only transaction are follower reads.
      RETURN_NOT_OK(conn.Execute("COMMIT"));
    }
    return Status::OK();
  }

  Status CheckReadsOnEveryTserver(const std::string& when) {
    for (size_t i = 0; i != cluster_->num_tablet_servers(); ++i) {
      RETURN_NOT_OK(CheckReads(i, when));
    }
    return Status::OK();
  }

  // The rocksdb_bloom_filter_checked counters of the table's tablets, over all tservers.
  Result<int64_t> FiltersChecked(const std::string& table) {
    int64_t result = 0;
    for (size_t i = 0; i != cluster_->num_tablet_servers(); ++i) {
      auto* ts = cluster_->tablet_server(i);
      auto tablets = VERIFY_RESULT(cluster_->ListTablets(ts));
      for (const auto& status : tablets.status_and_schema()) {
        if (status.tablet_status().table_name() != table) {
          continue;
        }
        result += VERIFY_RESULT(ts->GetMetric<int64_t>(
            "tablet", status.tablet_status().tablet_id().c_str(),
            "rocksdb_bloom_filter_checked", "value"));
      }
    }
    return result;
  }

  // The flag should be in allowed_preview_flags_csv first.
  Status SetPreviewFlag(size_t i, bool value) {
    auto* ts = cluster_->tablet_server(i);
    RETURN_NOT_OK(cluster_->SetFlag(ts, "allowed_preview_flags_csv", kFlag));
    RETURN_NOT_OK(cluster_->SetFlag(ts, kFlag, value ? "true" : "false"));
    auto conn = VERIFY_RESULT(CreateConnToTs(i));
    const std::string expected = value ? "on" : "off";
    return WaitFor([&conn, &expected]() -> Result<bool> {
      return VERIFY_RESULT(conn.FetchRow<std::string>(Format("SHOW $0", kSetting))) == expected;
    }, 30s * kTimeMultiplier, Format("$0 = $1 on tserver $2", kSetting, expected, i));
  }

  // For each table, its rows by k3.
  std::map<std::string, std::map<int, std::string>> model_;
  std::map<std::string, std::vector<int>> lookup_keys_;
};

INSTANTIATE_TEST_SUITE_P(
    UpgradeFrom_2026_1_4_0, YsqlMajorUpgradeBloomFilterPrefixTest,
    ::testing::Values(kBuild_2026_1_4_0));

// SST files written before finalize should not have DocKeyPrefixFilter.<k>, because the old version
// doesn't know this bloom filter.
TEST_P(YsqlMajorUpgradeBloomFilterPrefixTest, UpgradeAndRollbackKeepFiles) {
  for (const auto& statement : {
      "CREATE TABLE r (k1 INT, k2 INT, k3 INT, v INT, PRIMARY KEY (k1 ASC, k2 ASC, k3 ASC))",
      "CREATE TABLE h (k1 INT, k2 INT, k3 INT, v INT, PRIMARY KEY ((k1, k2) HASH, k3 ASC))"}) {
    ASSERT_OK(ExecuteStatement(statement));
  }
  ASSERT_OK(WriteRows(kAnyTserver, 0, 300, {"r", "h"}));
  ASSERT_OK(FlushAll());
  const auto files_before = ASSERT_RESULT(FileFilters());
  ASSERT_FALSE(files_before.empty());
  ASSERT_OK(CheckNoPrefixFilterFile("old release"));

  ASSERT_OK(UpgradeClusterToMixedMode());
  // During the upgrade every DDL but on temporary tables fails.
  for (size_t ts : {kMixedModeTserverNew, kMixedModeTserverOld}) {
    auto conn = ASSERT_RESULT(CreateConnToTs(ts));
    const auto s = conn.Execute("CREATE TABLE d (k INT PRIMARY KEY)");
    ASSERT_NOK(s) << "tserver " << ts;
    ASSERT_STR_CONTAINS(s.ToString(), "not allowed during a major YSQL upgrade");
  }
  ASSERT_OK(WriteRows(kMixedModeTserverNew, 1000, 200, {"r", "h"}));
  ASSERT_OK(WriteRows(kMixedModeTserverOld, 2000, 200, {"r", "h"}));
  ASSERT_OK(FlushAll());
  ASSERT_OK(CheckNoPrefixFilterFile("mixed mode"));
  ASSERT_OK(CheckReadsOnEveryTserver("mixed mode"));

  // The steps of RollbackUpgradeFromMixedMode(), with reads in between.
  ASSERT_OK(RollbackVolatileAutoFlags());
  ASSERT_OK(RestartTServerInOldVersion(
      *cluster_->tablet_server(kMixedModeTserverNew), /* wait_for_cluster_to_stabilize= */ true));
  ASSERT_OK(CheckReadsOnEveryTserver("during rollback"));
  ASSERT_OK(RollbackYsqlMajorCatalogVersion());
  ASSERT_OK(RestartAllMastersInOldVersion(kNoDelayBetweenNodes));
  ASSERT_OK(SetMajorUpgradeCompatibilityIfNeeded(MajorUpgradeCompatibilityType::kNone));
  ASSERT_OK(CheckReadsOnEveryTserver("after rollback"));
  ASSERT_OK(CheckFilesKept(files_before, "after rollback"));
  ASSERT_OK(CheckNoPrefixFilterFile("after rollback"));

  ASSERT_OK(UpgradeClusterToMixedMode());
  ASSERT_OK(CheckReadsOnEveryTserver("mixed mode again"));
  ASSERT_OK(FinalizeUpgradeFromMixedMode());
  ASSERT_OK(CheckFilesKept(files_before, "after finalize"));
  ASSERT_OK(CheckReadsOnEveryTserver("after finalize"));

  for (size_t i = 0; i != cluster_->num_tablet_servers(); ++i) {
    ASSERT_OK(SetPreviewFlag(i, true));
  }
  ASSERT_OK(ExecuteStatement(
      "CREATE TABLE t (k1 INT, k2 INT, k3 INT, v INT, "
      "PRIMARY KEY (k1 ASC, k2 ASC, k3 ASC) WITH (yb_bloom_filter_prefix_columns = 2))"));
  ASSERT_OK(WriteRows(kAnyTserver, 3000, 300, {"t"}));
  ASSERT_OK(FlushAll());
  std::set<std::string> new_filters;
  for (const auto& [path, filter] : ASSERT_RESULT(FileFilters())) {
    if (filter.starts_with(kPrefixFilter)) {
      new_filters.insert(filter);
    }
  }
  ASSERT_EQ(new_filters, std::set<std::string>{"DocKeyPrefixFilter.2"});
  const auto checked_before = ASSERT_RESULT(FiltersChecked("t"));
  ASSERT_OK(CheckReadsOnEveryTserver("flag on"));
  ASSERT_GT(ASSERT_RESULT(FiltersChecked("t")), checked_before);

  // Tservers can have different flag values, and this should not affect results.
  constexpr size_t kFlagOff = 2;
  ASSERT_OK(SetPreviewFlag(kFlagOff, false));
  const auto files_flag_on = ASSERT_RESULT(FileFilters());
  for (size_t i = 0; i != cluster_->num_tablet_servers(); ++i) {
    ASSERT_OK(WriteRows(i, 4000 + static_cast<int>(i) * 100, 100, {"r", "h", "t"}));
    ASSERT_OK(cluster_->FlushTabletsOnSingleTServer(i, {}));
  }
  ASSERT_OK(FlushAll());
  for (size_t i = 0; i != cluster_->num_tablet_servers(); ++i) {
    std::set<std::string> filters;
    for (const auto& [path, filter] : ASSERT_RESULT(FileFilters())) {
      for (const auto& dir : cluster_->tablet_server(i)->GetDataDirs()) {
        if (path.starts_with(dir + "/") && !files_flag_on.contains(path)) {
          filters.insert(filter);
        }
      }
    }
    ASSERT_EQ(filters.contains("DocKeyPrefixFilter.2"), i != kFlagOff)
        << "tserver " << i << ": " << AsString(filters);
    ASSERT_TRUE(filters.contains("DocKeyV3Filter")) << "tserver " << i;
  }
  ASSERT_OK(CheckReadsOnEveryTserver("flag mixed across tservers"));
}

}  // namespace yb
