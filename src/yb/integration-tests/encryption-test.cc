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

#include <future>
#include <map>
#include <utility>

#include <gtest/gtest.h>
#include <rapidjson/document.h>

#include "yb/client/table.h"
#include "yb/client/table_handle.h"
#include "yb/client/yb_table_name.h"

#include "yb/encryption/encrypted_file_factory.h"
#include "yb/encryption/encryption_util.h"
#include "yb/encryption/header_manager.h"
#include "yb/encryption/header_manager_impl.h"
#include "yb/encryption/universe_key_manager.h"

#include "yb/gutil/casts.h"

#include "yb/integration-tests/cluster_itest_util.h"
#include "yb/integration-tests/yb_table_test_base.h"
#include "yb/integration-tests/yb_mini_cluster_test_base.h"
#include "yb/integration-tests/cluster_verifier.h"

#include "yb/master/encryption_manager.h"
#include "yb/master/master_backup.proxy.h"

#include "yb/rpc/rpc_controller.h"

#include "yb/tablet/metadata.pb.h"

#include "yb/tools/yb-admin_client.h"

#include "yb/tserver/tserver_service.pb.h"

#include "yb/util/backoff_waiter.h"
#include "yb/util/curl_util.h"
#include "yb/util/path_util.h"
#include "yb/util/random_util.h"
#include "yb/util/status_log.h"
#include "yb/util/stol_utils.h"
#include "yb/util/string_util.h"

using std::string;

DECLARE_int64(db_write_buffer_size);
DECLARE_int32(memstore_size_mb);
DECLARE_int32(load_balancer_max_concurrent_tablet_remote_bootstraps);
DECLARE_int32(heartbeat_interval_ms);
DECLARE_int64(encryption_counter_min);
DECLARE_int64(encryption_counter_max);

using namespace std::chrono_literals;

namespace yb {
namespace integration_tests {

constexpr uint32_t kNumKeys = 1024;
constexpr uint32_t kNumFlushes = 8;
constexpr uint32_t kNumCompactions = 2;
constexpr uint32_t kKeySize = 100;
constexpr uint32_t kCounterOverflowDefault = 0xFFFFFFE0;


class EncryptionTest : public YBTableTestBase, public testing::WithParamInterface<bool> {
 public:

  bool use_external_mini_cluster() override { return true; }

  bool use_yb_admin_client() override { return true; }

  bool enable_ysql() override { return false; }

  size_t num_tablet_servers() override {
    return 3;
  }

  size_t num_masters() override {
    return 3;
  }

  int num_tablets() override {
    return 3;
  }

  void SetUp() override {
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_load_balancer_max_concurrent_tablet_remote_bootstraps) = 1;

    YBTableTestBase::SetUp();
  }

  void BeforeCreateTable() override {
    ASSERT_NO_FATALS(AddUniverseKeys());
    ASSERT_NO_FATALS(RotateKey());
    // Wait for the key to be propagated to tserver through heartbeat.
    SleepFor(MonoDelta::FromMilliseconds(2 * FLAGS_heartbeat_interval_ms));
  }

  void WriteWorkload(uint32_t start, uint32_t end) {
    auto total_num_keys = end - start;
    for (uint32_t i = start; i < end; i++) {
      string s(kKeySize, 'a' + (i % 26));
      PutKeyValue(Format("k_$0", i), s);
      auto num_keys_written = i - start + 1;
      if (num_keys_written % (total_num_keys / kNumFlushes) == 0) {
        ASSERT_OK(client_->FlushTables({table_->id()}));
      }
      if (num_keys_written % (total_num_keys / kNumCompactions) == 0) {
        ASSERT_OK(client_->CompactTables({table_->id()}));
      }
    }
  }

  void VerifyWrittenRecords() {
    auto result_kvs = GetScanResults(client::TableRange(table_));
    for (uint32_t i = 0; i < result_kvs.size(); i++) {
      auto split = StringSplit(result_kvs[i].first, '_');
      int32_t key = CHECK_RESULT(CheckedStoInt<int32_t>(split.back()));
      ASSERT_EQ(Format("k_$0", key), result_kvs[i].first);
      ASSERT_TRUE(string(kKeySize, 'a' + (key % 26)) == result_kvs[i].second);
    }
  }

  void AddUniverseKeys() {
    AddUniverseKeys(ASSERT_RESULT(encryption::NewUniverseEncryptionAlgorithm()));
  }

  // Adds a universe key as strong as the data keys of algorithm.
  void AddUniverseKeys(encryption::EncryptionAlgorithmPB algorithm) {
    current_key_id_ = RandomHumanReadableString(16);
    auto bytes = RandomBytes(ASSERT_RESULT(encryption::UniverseKeySize(algorithm)));
    ASSERT_OK(yb_admin_client_->AddUniverseKeyToAllMasters(
        current_key_id_, std::string(bytes.begin(), bytes.end())));
    current_key_ = bytes;
  }

  Status WaitForAllMastersHaveLatestKeyInMemory() {
    return LoggedWaitFor([&]() -> Result<bool> {
      return yb_admin_client_->AllMastersHaveUniverseKeyInMemory(current_key_id_).ok();
    }, 30s, "Wait for all masters to have key in memory");
  }

  void RotateKey() {
    ASSERT_OK(WaitForAllMastersHaveLatestKeyInMemory());
    ASSERT_OK(yb_admin_client_->RotateUniverseKeyInMemory(current_key_id_));
    ASSERT_OK(yb_admin_client_->IsEncryptionEnabled());
  }

  Status WaitForLoadBalanced() {
    SleepFor(MonoDelta::FromSeconds(5));
    return LoggedWaitFor([&]() -> Result<bool> {
      return client_->IsLoadBalanced(
          narrow_cast<uint32_t>(external_mini_cluster()->num_tablet_servers()));
    }, MonoDelta::FromSeconds(30), "Wait for load balanced");
  }

  void DisableEncryption() {
    ASSERT_OK(yb_admin_client_->DisableEncryptionInMemory());
  }
  Result<rapidjson::Document> GetEncryptionKeyReport(ExternalTabletServer* ts) {
    faststring body;
    RETURN_NOT_OK(EasyCurl().FetchURL(
        Format("http://$0/api/v1/encryption-key-report?list_aes128_files",
               HostPort(ts->bind_host(), ts->http_port())),
        &body));
    rapidjson::Document doc;
    SCHECK(!doc.Parse(body.char_data(), body.length()).HasParseError(), IllegalState,
           Format("Failed to parse report: $0", body.ToString()));
    return doc;
  }

  // Waits until every tserver reports data_key_bits for new files.
  Status WaitForDataKeyBits(uint32_t data_key_bits) {
    return LoggedWaitFor([&]() -> Result<bool> {
      for (auto* ts : external_mini_cluster()->tserver_daemons()) {
        auto doc = VERIFY_RESULT(GetEncryptionKeyReport(ts));
        if (!doc.HasMember("data_key_bits_for_new_files") ||
            doc["data_key_bits_for_new_files"].GetUint() != data_key_bits) {
          return false;
        }
      }
      return true;
    }, 30s, Format("Wait for tservers to write $0-bit data keys", data_key_bits));
  }

  // Paths, across all tservers, of RocksDB files protected by an AES-128 data key or universe key.
  // IDENTITY holds only a random DB id, is written once and never rewritten, so it is skipped.
  Result<std::vector<std::string>> Aes128RocksDBPaths(bool sst_only) {
    std::vector<std::string> result;
    for (auto* ts : external_mini_cluster()->tserver_daemons()) {
      auto doc = VERIFY_RESULT(GetEncryptionKeyReport(ts));
      const auto& report = doc["report"];
      if (!report.HasMember("aes128_paths")) {
        continue;
      }
      for (const auto& path_value : report["aes128_paths"].GetArray()) {
        std::string path = path_value.GetString();
        if (path.find("/data/rocksdb/") == std::string::npos || path.ends_with("/IDENTITY")) {
          continue;
        }
        if (sst_only && !path.ends_with(".sst") && path.find(".sblock.") == std::string::npos) {
          continue;
        }
        result.push_back(path);
      }
    }
    return result;
  }

 protected:
  std::string current_key_id_ = "";
  std::vector<uint8_t> current_key_;
};

INSTANTIATE_TEST_CASE_P(TestWithCounterOverflow, EncryptionTest, ::testing::Bool());

TEST_P(EncryptionTest, BasicWriteRead) {
  if (GetParam()) {
    // If testing with counter overflow, make sure we set counter to a value that will overflow
    // for sst files.
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_encryption_counter_min) = kCounterOverflowDefault;
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_encryption_counter_max) = kCounterOverflowDefault;
  }

  WriteWorkload(0, kNumKeys);
  ASSERT_NO_FATALS(VerifyWrittenRecords());
  ClusterVerifier cv(external_mini_cluster());
  ASSERT_NO_FATALS(cv.CheckCluster());
}

TEST_F(EncryptionTest, MasterLeaderRestart) {
  WriteWorkload(0, kNumKeys);
  // Restart the master leader.
  auto* master_leader = external_mini_cluster()->GetLeaderMaster();
  master_leader->Shutdown();
  ASSERT_OK(master_leader->Restart());
  // Recreate the admin client after restarting master leader.
  CreateAdminClient();
  ASSERT_OK(WaitForAllMastersHaveLatestKeyInMemory());
  // Restart the tablet servers and make sure they can contact the new master leader for the key.
  for (size_t i = 0; i < external_mini_cluster()->num_tablet_servers(); i++) {
    external_mini_cluster()->tablet_server(i)->Shutdown();
    CHECK_OK(external_mini_cluster()->tablet_server(i)->Restart());
    SleepFor(MonoDelta::FromSeconds(5));\
    /*ASSERT_OK(external_mini_cluster()->WaitForTabletsRunning(
        external_mini_cluster()->tablet_server(i), MonoDelta::FromSeconds(30)));*/
  }

  ASSERT_OK(WaitForLoadBalanced());
  WriteWorkload(kNumKeys, 2 * kNumKeys);
  ASSERT_NO_FATALS(VerifyWrittenRecords());
  ClusterVerifier cv(external_mini_cluster());
  ASSERT_NO_FATALS(cv.CheckCluster());
}

TEST_F(EncryptionTest, AllMastersRestart) {
  WriteWorkload(0, kNumKeys);
  for (size_t i = 0; i < external_mini_cluster()->num_masters(); i++) {
    external_mini_cluster()->master(i)->Shutdown();
    CHECK_OK(external_mini_cluster()->master(i)->Restart());
  }

  ASSERT_OK(WaitForLoadBalanced());
  WriteWorkload(kNumKeys, 2 * kNumKeys);
  ASSERT_NO_FATALS(VerifyWrittenRecords());
  ClusterVerifier cv(external_mini_cluster());
  ASSERT_NO_FATALS(cv.CheckCluster());
}

TEST_F(EncryptionTest, RollingMasterRestart) {
  WriteWorkload(0, kNumKeys);
  for (size_t i = 0; i < external_mini_cluster()->num_masters(); i++) {
    external_mini_cluster()->master(i)->Shutdown();
    CHECK_OK(external_mini_cluster()->master(i)->Restart());
    ASSERT_OK(WaitForAllMastersHaveLatestKeyInMemory());
  }
  // Recreate the admin client after rolling the masters.
  CreateAdminClient();
  // Test that each master bootstraps from each other.
  ASSERT_NO_FATALS(AddUniverseKeys());
  ASSERT_NO_FATALS(RotateKey());

  ASSERT_OK(WaitForLoadBalanced());
  WriteWorkload(kNumKeys, 2 * kNumKeys);
  ASSERT_NO_FATALS(VerifyWrittenRecords());
  ClusterVerifier cv(external_mini_cluster());
  ASSERT_NO_FATALS(cv.CheckCluster());
}

TEST_F(EncryptionTest, AddServer) {
  // Write 1000 values, add a server, and write 1000 more.
  WriteWorkload(0, kNumKeys);
  ASSERT_OK(external_mini_cluster()->AddTabletServer());
  ASSERT_OK(WaitForLoadBalanced());
  WriteWorkload(kNumKeys, 2 * kNumKeys);
  ASSERT_NO_FATALS(VerifyWrittenRecords());
  ClusterVerifier cv(external_mini_cluster());
  ASSERT_NO_FATALS(cv.CheckCluster());
}

TEST_F(EncryptionTest, RotateKey) {
  // Write 1000 values, rotate a new key, and write 1000 more.
  WriteWorkload(0, kNumKeys);
  ASSERT_NO_FATALS(VerifyWrittenRecords());
  ASSERT_NO_FATALS(AddUniverseKeys());
  ASSERT_NO_FATALS(RotateKey());
  WriteWorkload(kNumKeys, 2 * kNumKeys);
  ASSERT_NO_FATALS(VerifyWrittenRecords());
  ClusterVerifier cv(external_mini_cluster());
  ASSERT_NO_FATALS(cv.CheckCluster());
}

TEST_F(EncryptionTest, DisableEncryptionAndRestartCluster) {
  // Write 1000 values, disable encryption, and write 1000 more.
  WriteWorkload(0, kNumKeys);
  ASSERT_NO_FATALS(VerifyWrittenRecords());
  ASSERT_NO_FATALS(DisableEncryption());
  WriteWorkload(kNumKeys, 2 * kNumKeys);
  ASSERT_NO_FATALS(VerifyWrittenRecords());
  ClusterVerifier cv(external_mini_cluster());
  ASSERT_NO_FATALS(cv.CheckCluster());
  auto* tablet_server = external_mini_cluster()->tablet_server(0);
  tablet_server->Shutdown();
  ASSERT_OK(tablet_server->Restart());
}

TEST_F(EncryptionTest, EmptyTable) {
  // No values added, make sure add server works with empty tables.
  ASSERT_OK(external_mini_cluster()->AddTabletServer());
  ASSERT_OK(WaitForLoadBalanced());
  ClusterVerifier cv(external_mini_cluster());
  ASSERT_NO_FATALS(cv.CheckCluster());
}

TEST_F(EncryptionTest, EnableEncryption) {
  // Disable encryption, add 1000 values, enable, and write 1000 more.
  ASSERT_NO_FATALS(DisableEncryption());
  WriteWorkload(0, kNumKeys);
  ASSERT_NO_FATALS(VerifyWrittenRecords());
  ASSERT_NO_FATALS(AddUniverseKeys());
  ASSERT_NO_FATALS(RotateKey());
  WriteWorkload(kNumKeys, 2 * kNumKeys);
  ASSERT_NO_FATALS(VerifyWrittenRecords());
  ClusterVerifier cv(external_mini_cluster());
  ASSERT_NO_FATALS(cv.CheckCluster());
}

TEST_F(EncryptionTest, ServerRestart) {
  WriteWorkload(0, kNumKeys);
  auto* tablet_server = external_mini_cluster()->tablet_server(0);
  tablet_server->Shutdown();
  ASSERT_OK(tablet_server->Restart());
  ASSERT_OK(external_mini_cluster()->WaitForTabletsRunning(
      tablet_server, MonoDelta::FromSeconds(30)));
  ClusterVerifier cv(external_mini_cluster());
  ASSERT_NO_FATALS(cv.CheckCluster());
}

TEST_F(EncryptionTest, MasterSendKeys) {
  // Test the following set of steps:
  // 1. Write some data with key1.
  // 2. Rotate to key2 and write some more data.
  // 3. Restart the masters all at once and just add key2 to the masters memory (similar to the YBA
  // task of just seeding with the latest key, so key1 is not in master memory).
  // 4. Restart a tserver, and make sure master sends it both key1 and key2.
  WriteWorkload(0, kNumKeys);
  ASSERT_NO_FATALS(AddUniverseKeys());
  ASSERT_NO_FATALS(RotateKey());
  WriteWorkload(kNumKeys, 2 * kNumKeys);
  for (size_t i = 0; i < external_mini_cluster()->num_masters(); i++) {
    external_mini_cluster()->master(i)->Shutdown();
  }
  for (size_t i = 0; i < external_mini_cluster()->num_masters(); i++) {
    ASSERT_OK(external_mini_cluster()->master(i)->Restart());
  }
  ASSERT_NOK(yb_admin_client_->AllMastersHaveUniverseKeyInMemory(current_key_id_));
  ASSERT_OK(yb_admin_client_->AddUniverseKeyToAllMasters(
        current_key_id_, std::string(current_key_.begin(), current_key_.end())));
  ASSERT_OK(WaitForAllMastersHaveLatestKeyInMemory());

  for (size_t i = 0; i < external_mini_cluster()->num_tablet_servers(); i++) {
    external_mini_cluster()->tablet_server(i)->Shutdown();
    ASSERT_OK(external_mini_cluster()->tablet_server(i)->Restart());
  }

  ClusterVerifier cv(external_mini_cluster());
  cv.SetVerificationTimeout(MonoDelta::FromSeconds(30));
  ASSERT_NO_FATALS(cv.CheckCluster());
}

TEST_F(EncryptionTest, AutoFlags) {
  // Test the following set of steps to ensure auto flags work properly with encryption
  // 1. Write some data with key1
  // 2. Promote auto flags with class kExternal to trigger an overwrite of the flagfile.
  // 3. Restart a tserver to ensure its able to properly Init and read the auto flagfile.
  WriteWorkload(0, kNumKeys);
  ASSERT_OK(yb_admin_client_->PromoteAutoFlags(ToString(AutoFlagClass::kExternal), true));

  SleepFor(MonoDelta::FromSeconds(5));

  for (size_t i = 0; i < external_mini_cluster()->num_tablet_servers(); i++) {
    external_mini_cluster()->tablet_server(i)->Shutdown();
    ASSERT_OK(external_mini_cluster()->tablet_server(i)->Restart());
  }

  ClusterVerifier cv(external_mini_cluster());
  cv.SetVerificationTimeout(MonoDelta::FromSeconds(30));
  ASSERT_NO_FATALS(cv.CheckCluster());
}

TEST_F(EncryptionTest, ShellModeMaster) {
  // Start a shell mode master and ensure that it eventually receives the universe key after RBS.
  auto new_master = ASSERT_RESULT(external_mini_cluster()->StartShellMaster());
  ASSERT_OK(external_mini_cluster()->ChangeConfig(new_master, consensus::ADD_SERVER));

  yb_admin_client_.reset();
  CreateAdminClient();
  ASSERT_OK(WaitForAllMastersHaveLatestKeyInMemory());
}

class WALReuseEncryptionTest : public EncryptionTest {
 public:
  size_t num_tablet_servers() override {
    return 1;
  }

  size_t num_masters() override {
    return 1;
  }

  int num_tablets() override {
    return 1;
  }

  void CustomizeExternalMiniCluster(ExternalMiniClusterOptions* opts) override {
    opts->extra_tserver_flags.push_back("--reuse_unclosed_segment_threshold_bytes=524288");
    opts->extra_master_flags.push_back("--reuse_unclosed_segment_threshold_bytes=524288");
    opts->replication_factor = 1;
  }

  void TestEncryptWALDataAfterWALReuse(bool rotate_key);
};

void WALReuseEncryptionTest::TestEncryptWALDataAfterWALReuse(bool rotate_key) {
  constexpr uint32_t kNumInsert = 100;
  auto* tablet_server = external_mini_cluster()->tablet_server(0);
  WriteWorkload(0, kNumInsert);
  tablet_server->Shutdown();
  ASSERT_OK(tablet_server->Restart());
  ASSERT_OK(external_mini_cluster()->WaitForTabletsRunning(
      tablet_server, MonoDelta::FromSeconds(30)));
  ClusterVerifier cv(external_mini_cluster());
  ASSERT_NO_FATALS(cv.CheckCluster());
  // Insert data after reuse log.
  WriteWorkload(kNumInsert, 2 * kNumInsert);
  auto current_segment_size =
      ASSERT_RESULT(external_mini_cluster()->GetSegmentCounts(tablet_server));
  ASSERT_EQ(1, current_segment_size);
  tablet_server->Shutdown();
  if (rotate_key) {
    ASSERT_NO_FATALS(AddUniverseKeys());
    ASSERT_NO_FATALS(RotateKey());
  }
  ASSERT_OK(tablet_server->Restart());
  // Verify the tablet can successfully finish boostrapping.
  ASSERT_OK(external_mini_cluster()->WaitForTabletsRunning(
      tablet_server, MonoDelta::FromSeconds(30)));
  ASSERT_NO_FATALS(cv.CheckCluster());
  // Verify number of WAL segment. If the key is changed, WAL will not be reused after restart.
  // Instead, it allocates a new segment to obtain the lastest universe key id.
  current_segment_size =
      ASSERT_RESULT(external_mini_cluster()->GetSegmentCounts(tablet_server));
  auto expect_segment_size = rotate_key ? 2 : 1;
  ASSERT_EQ(expect_segment_size, current_segment_size);
}

TEST_F_EX(EncryptionTest, EncryptWALDataAfterWALReuse,
    WALReuseEncryptionTest) {
  TestEncryptWALDataAfterWALReuse(false);
}

TEST_F_EX(EncryptionTest, EncryptWALDataAfterWALReuseWithRotateKey,
    WALReuseEncryptionTest) {
  TestEncryptWALDataAfterWALReuse(true);
}

class WALRolloverTest : public EncryptionTest {
 public:
  size_t num_tablet_servers() override {
    return 1;
  }

  size_t num_masters() override {
    return 1;
  }

  int num_tablets() override {
    return 1;
  }

  void CustomizeExternalMiniCluster(ExternalMiniClusterOptions* opts) override {
    opts->extra_tserver_flags.push_back("--initial_log_segment_size_bytes=262144");
    opts->extra_tserver_flags.push_back("--save_index_into_wal_segments=true");
    opts->replication_factor = 1;
  }
};

TEST_F_EX(EncryptionTest, WALRolloverAndRestart, WALRolloverTest) {
  auto* tablet_server = external_mini_cluster()->tablet_server(0);
  WriteWorkload(0, kNumKeys);
  auto current_segment_size =
      ASSERT_RESULT(external_mini_cluster()->GetSegmentCounts(tablet_server));
  // Verify WAL get rollovered.
  ASSERT_GT(current_segment_size, 1);
  tablet_server->Shutdown();
  // After restart, bootstrap will read all entries to make sure no corruption.
  ASSERT_OK(tablet_server->Restart());
  ASSERT_OK(external_mini_cluster()->WaitForTabletsRunning(
      tablet_server, MonoDelta::FromSeconds(30)));
  ClusterVerifier cv(external_mini_cluster());
  ASSERT_NO_FATALS(cv.CheckCluster());
}

// Starts like a universe that enabled encryption at rest on AES-128 before AES-256 became the
// default (16-byte data keys, 32-byte universe key) and follows the AES-128 to AES-256 migration
// runbook while the workload keeps running.
class EncryptionMigrationTest : public EncryptionTest {
 public:
  void CustomizeExternalMiniCluster(ExternalMiniClusterOptions* opts) override {
    opts->extra_master_flags.push_back("--encryption_new_universe_algorithm=AES_128_CTR");
  }

  void BeforeCreateTable() override {
    ASSERT_NO_FATALS(AddUniverseKeys(encryption::ENCRYPTION_ALGORITHM_AES_128_CTR));
    ASSERT_NO_FATALS(RotateKey());
    SleepFor(MonoDelta::FromMilliseconds(2 * FLAGS_heartbeat_interval_ms));
  }

};

TEST_F(EncryptionTest, NewUniverseUsesAes256) {
  ASSERT_OK(WaitForDataKeyBits(256));
  WriteWorkload(0, kNumKeys);
  ASSERT_EQ(ASSERT_RESULT(Aes128RocksDBPaths(/* sst_only= */ false)), std::vector<std::string>());
}

TEST_F_EX(EncryptionTest, MigrateFromAes128ToAes256, EncryptionMigrationTest) {
  ASSERT_OK(WaitForDataKeyBits(128));
  WriteWorkload(0, kNumKeys);
  ASSERT_FALSE(ASSERT_RESULT(Aes128RocksDBPaths(/* sst_only= */ true)).empty());

  // Runbook: rotate to a 48-byte universe key and opt in to 32-byte data keys. Restart tservers
  // one at a time, then force a full compaction: the compaction rewrites every SST file under the
  // new keys, and its version edit is the first since the restart, so RocksDB also writes a new
  // MANIFEST and CURRENT.
  ASSERT_NO_FATALS(AddUniverseKeys(encryption::ENCRYPTION_ALGORITHM_AES_256_CTR));
  ASSERT_NO_FATALS(RotateKey());
  // Rotating the universe key alone does not change the algorithm for new files.
  SleepFor(MonoDelta::FromMilliseconds(2 * FLAGS_heartbeat_interval_ms));
  ASSERT_OK(WaitForDataKeyBits(128));
  ASSERT_OK(yb_admin_client_->SetEncryptionAlgorithm(
      encryption::ENCRYPTION_ALGORITHM_AES_256_CTR));
  ASSERT_OK(WaitForDataKeyBits(256));
  WriteWorkload(kNumKeys, 2 * kNumKeys);

  for (auto* ts : external_mini_cluster()->tserver_daemons()) {
    ts->Shutdown();
    ASSERT_OK(ts->Restart());
    ASSERT_OK(external_mini_cluster()->WaitForTabletsRunning(ts, 30s));
  }
  ASSERT_OK(WaitForLoadBalanced());
  ASSERT_OK(client_->CompactTables({table_->id()}));

  ASSERT_OK(LoggedWaitFor([&]() -> Result<bool> {
    auto paths = VERIFY_RESULT(Aes128RocksDBPaths(/* sst_only= */ false));
    if (!paths.empty()) {
      LOG(INFO) << "Files still on AES-128 keys: " << AsString(paths);
    }
    return paths.empty();
  }, 60s, "Wait for all RocksDB files to be on AES-256 keys"));

  ASSERT_NO_FATALS(VerifyWrittenRecords());
  ClusterVerifier cv(external_mini_cluster());
  ASSERT_NO_FATALS(cv.CheckCluster());
}

// Lets WAL segments written under an old universe key be garbage-collected right after a flush,
// and marks a stopped tserver as not live quickly.
class EncryptionKeyRetirementTest : public EncryptionTest {
 public:
  void CustomizeExternalMiniCluster(ExternalMiniClusterOptions* opts) override {
    opts->extra_tserver_flags.push_back("--log_min_segments_to_retain=1");
    // Must stay below log_min_seconds_to_retain + update_min_cdc_indices_interval_secs, so it is
    // lowered before log_min_seconds_to_retain.
    opts->extra_tserver_flags.push_back("--xcluster_checkpoint_max_staleness_secs=30");
    opts->extra_tserver_flags.push_back("--log_min_seconds_to_retain=0");
    opts->extra_master_flags.push_back("--tserver_unresponsive_timeout_ms=5000");
  }

  static const master::UniverseKeyUsagePB* FindKey(
      const master::GetUniverseKeyUsageResponsePB& resp, const std::string& key_id) {
    for (const auto& key : resp.keys()) {
      if (key.universe_key_id() == key_id) {
        return &key;
      }
    }
    return nullptr;
  }

  static bool InUse(const master::GetUniverseKeyUsageResponsePB& resp, const std::string& key_id) {
    const auto* key = FindKey(resp, key_id);
    return key && !key->tserver_uuids().empty();
  }

  static std::vector<std::string> UnusedKeyIds(const master::GetUniverseKeyUsageResponsePB& resp) {
    std::vector<std::string> result;
    for (const auto& key : resp.keys()) {
      if (key.in_registry() && !key.is_latest() && key.tserver_uuids().empty()) {
        result.push_back(key.universe_key_id());
      }
    }
    return result;
  }

  // Removes the keys that GetUniverseKeyUsage reports as unused, after checking they are expected.
  Status RemoveUnusedKeys(const std::vector<std::string>& expected) {
    auto resp = VERIFY_RESULT(yb_admin_client_->GetUniverseKeyUsage());
    SCHECK(resp.blockers().empty(), IllegalState, resp.ShortDebugString());
    auto unused = UnusedKeyIds(resp);
    SCHECK_EQ(unused, expected, IllegalState, resp.ShortDebugString());
    return yb_admin_client_->RemoveUniverseKeys(unused);
  }

  Status RollingRestartTServers() {
    for (auto* ts : external_mini_cluster()->tserver_daemons()) {
      ts->Shutdown();
      RETURN_NOT_OK(ts->Restart());
      RETURN_NOT_OK(external_mini_cluster()->WaitForTabletsRunning(ts, 30s));
    }
    return WaitForLoadBalanced();
  }

  // Follows the key retirement steps: restart every tserver, which rewrites the files that are
  // otherwise written once under the current key, then compact and flush, so that SST files and
  // WAL segments are rewritten. Waits until no file on any tserver needs old_key_id.
  Status MoveFilesOffKey(const std::string& old_key_id) {
    RETURN_NOT_OK(RollingRestartTServers());
    RETURN_NOT_OK(client_->CompactTables({table_->id()}));
    return LoggedWaitFor([&]() -> Result<bool> {
      RETURN_NOT_OK(client_->FlushTables({table_->id()}));
      auto resp = VERIFY_RESULT(yb_admin_client_->GetUniverseKeyUsage());
      LOG(INFO) << "Universe key usage: " << resp.ShortDebugString();
      return resp.blockers().empty() && !InUse(resp, old_key_id);
    }, 120s, Format("Wait for no file to need universe key $0", old_key_id));
  }

  // Inode of each tablet's RocksDB IDENTITY file, by path. A rewrite renames a new file over the
  // old one, which changes the inode.
  Result<std::map<std::string, uint64_t>> IdentityINodes() {
    std::map<std::string, uint64_t> result;
    for (auto* ts : external_mini_cluster()->tserver_daemons()) {
      RETURN_NOT_OK(Env::Default()->Walk(
          ts->GetRootDir(), Env::PRE_ORDER,
          [&result](Env::FileType type, const std::string& dir, const std::string& name) -> Status {
            const auto path = JoinPathSegments(dir, name);
            if (type == Env::FILE_TYPE && name == "IDENTITY" &&
                path.find("/data/rocksdb/") != std::string::npos &&
                path.find(".snapshots") == std::string::npos) {
              result[path] = VERIFY_RESULT(Env::Default()->GetFileINode(path));
            }
            return Status::OK();
          }));
    }
    return result;
  }

  // Restarted tservers fetch the updated registry, so this checks that no file needs a removed key.
  void VerifyAfterRestart() {
    ASSERT_OK(RollingRestartTServers());
    ASSERT_NO_FATALS(VerifyWrittenRecords());
    ClusterVerifier cv(external_mini_cluster());
    ASSERT_NO_FATALS(cv.CheckCluster());
  }
};

TEST_F_EX(EncryptionTest, RetireKeyAfterRotation, EncryptionKeyRetirementTest) {
  const auto old_key_id = current_key_id_;
  WriteWorkload(0, kNumKeys);

  // With a tserver down, the usage report covers the others and names the down tserver as a
  // blocker, and removal refuses.
  auto* stopped_ts = external_mini_cluster()->tablet_server(0);
  stopped_ts->Shutdown();
  ASSERT_OK(LoggedWaitFor([&]() -> Result<bool> {
    auto resp = VERIFY_RESULT(yb_admin_client_->GetUniverseKeyUsage());
    if (resp.blockers_size() != 1) {
      return false;
    }
    SCHECK_EQ(resp.blockers(0).tserver_uuid(), stopped_ts->uuid(), IllegalState,
              resp.ShortDebugString());
    SCHECK(InUse(resp, old_key_id), IllegalState, resp.ShortDebugString());
    return true;
  }, 30s, "Wait for the usage report to name the down tserver"));
  auto remove_with_ts_down = yb_admin_client_->RemoveUniverseKeys({old_key_id});
  ASSERT_NOK(remove_with_ts_down);
  ASSERT_STR_CONTAINS(remove_with_ts_down.ToString(), stopped_ts->uuid());
  ASSERT_OK(stopped_ts->Restart());
  ASSERT_OK(external_mini_cluster()->WaitForTabletsRunning(stopped_ts, 30s));

  // Without the persisted registry, a master leader may not know every tserver.
  ASSERT_OK(external_mini_cluster()->SetFlagOnMasters("persist_tserver_registry", "false"));
  auto no_registry = ASSERT_RESULT(yb_admin_client_->GetUniverseKeyUsage());
  ASSERT_EQ(no_registry.blockers_size(), 1) << no_registry.ShortDebugString();
  ASSERT_STR_CONTAINS(no_registry.blockers(0).reason(), "persist_tserver_registry");
  ASSERT_NOK(yb_admin_client_->RemoveUniverseKeys({old_key_id}));
  ASSERT_OK(external_mini_cluster()->SetFlagOnMasters("persist_tserver_registry", "true"));

  ASSERT_NO_FATALS(AddUniverseKeys());
  ASSERT_NO_FATALS(RotateKey());
  SleepFor(MonoDelta::FromMilliseconds(2 * FLAGS_heartbeat_interval_ms));
  WriteWorkload(kNumKeys, 2 * kNumKeys);

  // Files written before the rotation still need the old key.
  auto resp = ASSERT_RESULT(yb_admin_client_->GetUniverseKeyUsage());
  ASSERT_TRUE(InUse(resp, old_key_id)) << resp.ShortDebugString();
  ASSERT_EQ(UnusedKeyIds(resp), std::vector<std::string>());
  auto remove_in_use = yb_admin_client_->RemoveUniverseKeys({old_key_id});
  ASSERT_NOK(remove_in_use);
  ASSERT_STR_CONTAINS(remove_in_use.ToString(), "in use");

  ASSERT_OK(MoveFilesOffKey(old_key_id));
  ASSERT_OK(RemoveUnusedKeys({old_key_id}));
  resp = ASSERT_RESULT(yb_admin_client_->GetUniverseKeyUsage());
  ASSERT_EQ(FindKey(resp, old_key_id), nullptr) << resp.ShortDebugString();
  ASSERT_NOK(yb_admin_client_->RemoveUniverseKeys({old_key_id}));
  // Every tserver encrypts new files with the latest key, so it is in use.
  const auto* latest = FindKey(resp, current_key_id_);
  ASSERT_NE(latest, nullptr) << resp.ShortDebugString();
  ASSERT_TRUE(latest->is_latest()) << resp.ShortDebugString();
  ASSERT_TRUE(InUse(resp, current_key_id_)) << resp.ShortDebugString();
  auto remove_latest = yb_admin_client_->RemoveUniverseKeys({current_key_id_});
  ASSERT_NOK(remove_latest);
  ASSERT_STR_CONTAINS(remove_latest.ToString(), "in use");

  // With no stale key left, opening a tablet does not rewrite IDENTITY. Tablets that moved during
  // the restarts are not compared.
  const auto identity_before = ASSERT_RESULT(IdentityINodes());
  ASSERT_NO_FATALS(VerifyAfterRestart());
  const auto identity_after = ASSERT_RESULT(IdentityINodes());
  size_t compared = 0;
  for (const auto& [path, inode] : identity_before) {
    auto it = identity_after.find(path);
    if (it != identity_after.end()) {
      EXPECT_EQ(it->second, inode) << path;
      ++compared;
    }
  }
  ASSERT_GT(compared, 0);
}

// A tablet server that registers while the master collects key usage was not asked, so removal
// refuses and asks for a retry. The retry includes it.
TEST_F_EX(EncryptionTest, RemoveRefusesTServerRegisteredDuringCollection,
          EncryptionKeyRetirementTest) {
  WriteWorkload(0, kNumKeys);
  constexpr auto kPauseFlag = "TEST_pause_after_collecting_universe_key_usage";
  auto* leader = external_mini_cluster()->GetLeaderMaster();
  LogWaiter paused(leader, Format("Pausing due to flag $0", kPauseFlag));
  ASSERT_OK(external_mini_cluster()->SetFlag(leader, kPauseFlag, "true"));
  auto remove = std::async(std::launch::async, [this] {
    return yb_admin_client_->RemoveUniverseKeys({current_key_id_});
  });
  ASSERT_OK(paused.WaitFor(30s));
  ASSERT_OK(external_mini_cluster()->AddTabletServer());
  ASSERT_OK(external_mini_cluster()->SetFlag(leader, kPauseFlag, "false"));
  auto result = remove.get();
  ASSERT_NOK(result);
  ASSERT_STR_CONTAINS(result.ToString(), "Registered while universe key usage");

  ASSERT_OK(LoggedWaitFor([&]() -> Result<bool> {
    auto resp = VERIFY_RESULT(yb_admin_client_->GetUniverseKeyUsage());
    LOG(INFO) << "Universe key usage: " << resp.ShortDebugString();
    return resp.blockers().empty();
  }, 60s, "Wait for the new tablet server to report its universe key usage"));
}

// A key rotated in during collection may be used by a tserver that already reported, so it is
// not known to be unused.
TEST_F_EX(EncryptionTest, RemoveRefusesKeyRotatedDuringCollection, EncryptionKeyRetirementTest) {
  const auto old_key_id = current_key_id_;
  constexpr auto kPauseFlag = "TEST_pause_after_collecting_universe_key_usage";
  auto* leader = external_mini_cluster()->GetLeaderMaster();
  LogWaiter paused(leader, Format("Pausing due to flag $0", kPauseFlag));
  ASSERT_OK(external_mini_cluster()->SetFlag(leader, kPauseFlag, "true"));
  auto remove = std::async(std::launch::async, [this, &old_key_id] {
    return yb_admin_client_->RemoveUniverseKeys({old_key_id});
  });
  ASSERT_OK(paused.WaitFor(30s));
  ASSERT_NO_FATALS(AddUniverseKeys());
  ASSERT_NO_FATALS(RotateKey());
  ASSERT_OK(external_mini_cluster()->SetFlag(leader, kPauseFlag, "false"));
  auto result = remove.get();
  ASSERT_NOK(result);
  ASSERT_STR_CONTAINS(result.ToString(), "universe key registry changed");
  auto resp = ASSERT_RESULT(yb_admin_client_->GetUniverseKeyUsage());
  ASSERT_TRUE(resp.blockers().empty()) << resp.ShortDebugString();
}

// A remote bootstrap copies files under the source's keys, so a tserver running one is a blocker.
TEST_F_EX(EncryptionTest, KeyUsageReportsRemoteBootstrap, EncryptionKeyRetirementTest) {
  WriteWorkload(0, kNumKeys);
  ASSERT_OK(external_mini_cluster()->AddTabletServer(
      ExternalMiniClusterOptions::kDefaultStartCqlProxy, {"--TEST_pause_before_remote_bootstrap"}));
  auto* new_ts = external_mini_cluster()->tablet_server(num_tablet_servers());
  ASSERT_OK(LoggedWaitFor([&]() -> Result<bool> {
    auto resp = VERIFY_RESULT(yb_admin_client_->GetUniverseKeyUsage());
    LOG(INFO) << "Universe key usage: " << resp.ShortDebugString();
    for (const auto& blocker : resp.blockers()) {
      if (blocker.tserver_uuid() == new_ts->uuid() &&
          blocker.reason().find("moved files while universe key usage") != std::string::npos) {
        return true;
      }
    }
    return false;
  }, 60s, "Wait for the new tablet server's remote bootstrap to be a blocker"));
  ASSERT_OK(
      external_mini_cluster()->SetFlag(new_ts, "TEST_pause_before_remote_bootstrap", "false"));
}

// A remote bootstrap can copy files to a tablet server after its walk, from a source that drops its
// copy before its own walk, so neither walk sees them. Relocations are counted until every walk has
// finished, so a remote bootstrap after all the walks still makes removal refuse.
TEST_F_EX(EncryptionTest, RemoveRefusesRemoteBootstrapAfterWalk, EncryptionKeyRetirementTest) {
  WriteWorkload(0, kNumKeys);
  ASSERT_OK(external_mini_cluster()->SetFlagOnMasters("enable_load_balancing", "false"));
  ASSERT_OK(external_mini_cluster()->AddTabletServer());
  ASSERT_OK(external_mini_cluster()->WaitForTabletServerCount(num_tablet_servers() + 1, 30s));
  auto* new_ts = external_mini_cluster()->tablet_server(num_tablet_servers());

  constexpr auto kPauseFlag = "TEST_pause_after_collecting_universe_key_usage";
  auto* leader = external_mini_cluster()->GetLeaderMaster();
  LogWaiter paused(leader, Format("Pausing due to flag $0", kPauseFlag));
  ASSERT_OK(external_mini_cluster()->SetFlag(leader, kPauseFlag, "true"));
  auto remove = std::async(std::launch::async, [this] {
    return yb_admin_client_->RemoveUniverseKeys({current_key_id_});
  });
  ASSERT_OK(paused.WaitFor(30s));
  // Every tablet server has walked, the new one with no tablets yet.
  ASSERT_OK(external_mini_cluster()->SetFlagOnMasters("enable_load_balancing", "true"));
  ASSERT_OK(LoggedWaitFor([&]() -> Result<bool> {
    for (const auto& tablet : VERIFY_RESULT(external_mini_cluster()->GetTablets(new_ts))) {
      if (tablet.state() == tablet::RUNNING) {
        return true;
      }
    }
    return false;
  }, 60s, "Wait for a tablet to be remote bootstrapped to the new tablet server"));
  ASSERT_OK(external_mini_cluster()->SetFlag(leader, kPauseFlag, "false"));
  auto result = remove.get();
  ASSERT_NOK(result);
  ASSERT_STR_CONTAINS(result.ToString(), new_ts->uuid());
  ASSERT_STR_CONTAINS(
      result.ToString(), "operations moved files while universe key usage was collected");
}

// A backup restore copies files from another universe into an imported snapshot before restoring
// it, and no tablet server counts that copy, so an imported snapshot that is not restored blocks
// removal until it is restored or deleted.
TEST_F_EX(EncryptionTest, KeyUsageReportsUnrestoredImportedSnapshot, EncryptionKeyRetirementTest) {
  WriteWorkload(0, kNumKeys);
  auto proxy = external_mini_cluster()->GetLeaderMasterProxy<master::MasterBackupProxy>();
  master::CreateSnapshotRequestPB create_req;
  create_req.add_tables()->set_table_id(table_->id());
  create_req.set_imported(true);
  master::CreateSnapshotResponsePB create_resp;
  rpc::RpcController create_rpc;
  create_rpc.set_timeout(30s);
  ASSERT_OK(proxy.CreateSnapshot(create_req, &create_resp, &create_rpc));
  ASSERT_FALSE(create_resp.has_error()) << create_resp.ShortDebugString();

  auto resp = ASSERT_RESULT(yb_admin_client_->GetUniverseKeyUsage());
  ASSERT_EQ(resp.blockers_size(), 1) << resp.ShortDebugString();
  ASSERT_STR_CONTAINS(resp.blockers(0).reason(), "Imported snapshot");
  auto result = yb_admin_client_->RemoveUniverseKeys({current_key_id_});
  ASSERT_NOK(result);
  ASSERT_STR_CONTAINS(result.ToString(), "Imported snapshot");

  master::DeleteSnapshotRequestPB delete_req;
  delete_req.set_snapshot_id(create_resp.snapshot_id());
  master::DeleteSnapshotResponsePB delete_resp;
  rpc::RpcController delete_rpc;
  delete_rpc.set_timeout(30s);
  ASSERT_OK(proxy.DeleteSnapshot(delete_req, &delete_resp, &delete_rpc));
  ASSERT_FALSE(delete_resp.has_error()) << delete_resp.ShortDebugString();
  ASSERT_OK(LoggedWaitFor([&]() -> Result<bool> {
    auto resp = VERIFY_RESULT(yb_admin_client_->GetUniverseKeyUsage());
    LOG(INFO) << "Universe key usage: " << resp.ShortDebugString();
    return resp.blockers().empty();
  }, 60s, "Wait for the deleted imported snapshot to stop blocking"));
}

// Each tserver reports the key it encrypts new files with, even before it has written any file
// under it, because a tserver that has not yet heard of a newer key keeps using it.
TEST_F_EX(EncryptionTest, KeyUsageIncludesTServerLatestKey, EncryptionKeyRetirementTest) {
  ASSERT_NO_FATALS(AddUniverseKeys());
  ASSERT_NO_FATALS(RotateKey());
  SleepFor(MonoDelta::FromMilliseconds(2 * FLAGS_heartbeat_interval_ms));
  auto resp = ASSERT_RESULT(yb_admin_client_->GetUniverseKeyUsage());
  const auto* key = FindKey(resp, current_key_id_);
  ASSERT_NE(key, nullptr) << resp.ShortDebugString();
  ASSERT_EQ(static_cast<size_t>(key->tserver_uuids_size()), num_tablet_servers())
      << resp.ShortDebugString();
}

// A tserver that is live but does not answer is reported as a blocker in time for the client to
// receive the response, rather than the client timing out.
TEST_F_EX(EncryptionTest, KeyUsageReportsUnresponsiveTServer, EncryptionKeyRetirementTest) {
  auto* paused_ts = external_mini_cluster()->tablet_server(0);
  ASSERT_OK(paused_ts->Pause());
  ScopedResumeExternalDaemon resume(paused_ts);
  auto resp = ASSERT_RESULT(yb_admin_client_->GetUniverseKeyUsage());
  ASSERT_EQ(resp.blockers_size(), 1) << resp.ShortDebugString();
  ASSERT_EQ(resp.blockers(0).tserver_uuid(), paused_ts->uuid()) << resp.ShortDebugString();
}

// With no live tserver there is nothing to ask, so the master finishes on the RPC thread.
TEST_F_EX(EncryptionTest, KeyUsageWithNoLiveTServer, EncryptionKeyRetirementTest) {
  for (auto* ts : external_mini_cluster()->tserver_daemons()) {
    ts->Shutdown();
  }
  master::GetUniverseKeyUsageResponsePB resp;
  ASSERT_OK(WaitFor([this, &resp]() -> Result<bool> {
    resp = VERIFY_RESULT(yb_admin_client_->GetUniverseKeyUsage());
    return std::cmp_equal(resp.blockers_size(), num_tablet_servers());
  }, 30s, "All tablet servers reported as not live"));
  ASSERT_NOK(yb_admin_client_->RemoveUniverseKeys({current_key_id_}));
  for (auto* ts : external_mini_cluster()->tserver_daemons()) {
    ASSERT_OK(ts->Restart());
  }
}

TEST_F_EX(EncryptionTest, RetireKeyAfterDisablingEncryption, EncryptionKeyRetirementTest) {
  const auto old_key_id = current_key_id_;
  WriteWorkload(0, kNumKeys);
  ASSERT_NO_FATALS(DisableEncryption());
  SleepFor(MonoDelta::FromMilliseconds(2 * FLAGS_heartbeat_interval_ms));
  WriteWorkload(kNumKeys, 2 * kNumKeys);

  auto resp = ASSERT_RESULT(yb_admin_client_->GetUniverseKeyUsage());
  ASSERT_TRUE(InUse(resp, old_key_id)) << resp.ShortDebugString();

  ASSERT_OK(MoveFilesOffKey(old_key_id));
  ASSERT_OK(RemoveUnusedKeys({old_key_id}));
  resp = ASSERT_RESULT(yb_admin_client_->GetUniverseKeyUsage());
  ASSERT_EQ(resp.keys_size(), 0) << resp.ShortDebugString();

  ASSERT_NO_FATALS(VerifyAfterRestart());
}

// A tombstoned replica is never opened, so its metadata moves off an old key only when its
// tserver restarts.
TEST_F_EX(EncryptionTest, RetireKeyWithTombstones, EncryptionKeyRetirementTest) {
  const auto old_key_id = current_key_id_;
  WriteWorkload(0, kNumKeys);
  // Moving replicas to a new tserver tombstones them on the others, under the old key.
  ASSERT_OK(external_mini_cluster()->AddTabletServer());
  ASSERT_OK(WaitForLoadBalanced());
  ASSERT_NO_FATALS(AddUniverseKeys());
  ASSERT_NO_FATALS(RotateKey());
  ASSERT_OK(MoveFilesOffKey(old_key_id));
  ASSERT_OK(RemoveUnusedKeys({old_key_id}));
}

// Removing every key keeps the operator's algorithm for when encryption is enabled again.
TEST_F_EX(EncryptionTest, RetireAllKeysKeepsAlgorithm, EncryptionKeyRetirementTest) {
  const auto old_key_id = current_key_id_;
  ASSERT_OK(yb_admin_client_->SetEncryptionAlgorithm(
      encryption::ENCRYPTION_ALGORITHM_AES_128_CTR));
  ASSERT_NO_FATALS(DisableEncryption());
  SleepFor(MonoDelta::FromMilliseconds(2 * FLAGS_heartbeat_interval_ms));
  WriteWorkload(0, kNumKeys);
  ASSERT_OK(MoveFilesOffKey(old_key_id));
  ASSERT_OK(RemoveUnusedKeys({old_key_id}));

  ASSERT_NO_FATALS(AddUniverseKeys());
  ASSERT_NO_FATALS(RotateKey());
  ASSERT_OK(WaitForDataKeyBits(128));
}

} // namespace integration_tests
} // namespace yb
