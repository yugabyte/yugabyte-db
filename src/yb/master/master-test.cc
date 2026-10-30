// Licensed to the Apache Software Foundation (ASF) under one
// or more contributor license agreements.  See the NOTICE file
// distributed with this work for additional information
// regarding copyright ownership.  The ASF licenses this file
// to you under the Apache License, Version 2.0 (the
// "License"); you may not use this file except in compliance
// with the License.  You may obtain a copy of the License at
//
//   http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing,
// software distributed under the License is distributed on an
// "AS IS" BASIS, WITHOUT WARRANTIES OR CONDITIONS OF ANY
// KIND, either express or implied.  See the License for the
// specific language governing permissions and limitations
// under the License.
//
// The following only applies to changes made to this file as part of YugabyteDB development.
//
// Portions Copyright (c) YugabyteDB, Inc.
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

#include <algorithm>
#include <memory>
#include <string>
#include <tuple>
#include <vector>

#include <gtest/gtest.h>

#include "yb/common/common_net.h"
#include "yb/common/entity_ids.h"
#include "yb/common/hybrid_time.h"
#include "yb/common/pg_types.h"
#include "yb/common/ql_type.h"
#include "yb/common/schema.h"
#include "yb/common/wire_protocol.h"
#include "yb/common/ysql_operation_lease.h"

#include "yb/docdb/docdb_compaction_context.h"

#include "yb/encryption/encryption.pb.h"

#include "yb/gutil/casts.h"

#include "yb/master/catalog_manager.h"
#include "yb/master/master-test_base.h"
#include "yb/master/master.h"
#include "yb/master/master_admin.proxy.h"
#include "yb/master/master_call_home.h"
#include "yb/master/master_client.proxy.h"
#include "yb/master/master_cluster_client.h"
#include "yb/master/master_ddl.proxy.h"
#include "yb/master/master_replication.pb.h"
#include "yb/master/master_replication.proxy.h"
#include "yb/master/master_ysql_lease_client.h"
#include "yb/master/master_error.h"
#include "yb/master/master_heartbeat.proxy.h"
#include "yb/master/mini_master.h"
#include "yb/master/sys_catalog.h"
#include "yb/master/sys_catalog_constants.h"
#include "yb/master/ts_manager.h"
#include "yb/master/ysql_db_pin_index.h"

#include "yb/rpc/connection_context.h"
#include "yb/rpc/messenger.h"
#include "yb/rpc/proxy.h"
#include "yb/rpc/service_pool.h"
#include "yb/rpc/yb_rpc.h"

#include "yb/server/call_home-test-util.h"
#include "yb/server/server_base.proxy.h"

#include "yb/tablet/tablet_metadata.h"
#include "yb/tablet/tablet_peer.h"

#include "yb/tserver/tserver_admin.service.h"
#include "yb/tserver/tserver_service.proxy.h"

#include "yb/util/backoff_waiter.h"
#include "yb/util/countdown_latch.h"
#include "yb/util/format.h"
#include "yb/util/metrics.h"
#include "yb/util/monotime.h"
#include "yb/util/pb_util.h"
#include "yb/util/scope_exit.h"
#include "yb/util/status.h"
#include "yb/util/status_format.h"
#include "yb/util/status_log.h"
#include "yb/util/storage_tier.h"
#include "yb/util/thread.h"

using std::make_shared;
using std::shared_ptr;
using std::string;
using std::vector;

DECLARE_double(leader_failure_max_missed_heartbeat_periods);
DECLARE_int32(TEST_simulate_slow_table_create_secs);
DECLARE_bool(TEST_return_error_if_namespace_not_found);
DECLARE_bool(TEST_hang_on_namespace_transition);
DECLARE_int32(TEST_sys_catalog_write_rejection_percentage);
DECLARE_bool(TEST_tablegroup_master_only);
DECLARE_bool(TEST_simulate_port_conflict_error);
DECLARE_bool(master_register_ts_check_desired_host_port);
DECLARE_string(use_private_ip);
DECLARE_bool(master_join_existing_universe);
DECLARE_bool(master_enable_universe_uuid_heartbeat_check);
DECLARE_bool(enable_ysql);
DECLARE_bool(enable_qos);
DECLARE_bool(enable_db_history_retention_pins);
DECLARE_int32(db_history_retention_pin_max_txn_age_sec);
DECLARE_int32(qos_max_db_count);
DECLARE_int32(timestamp_syscatalog_history_retention_interval_sec);
DECLARE_int32(tserver_unresponsive_timeout_ms);
DECLARE_uint32(initial_tserver_registration_duration_secs);
DECLARE_bool(catalog_manager_check_ts_count_for_create_table);
DECLARE_bool(enable_tiered_storage);
DECLARE_string(TEST_master_universe_uuid);
DECLARE_bool(persist_tserver_registry);
DECLARE_bool(send_leader_blacklisted_tservers_on_heartbeat);
DECLARE_bool(skip_fields_moved_to_xcluster_guarded_info);
DECLARE_bool(skip_tserver_version_checks);

METRIC_DECLARE_gauge_uint64(block_cache_usage);

namespace yb::master {


class MasterTest : public MasterTestBase {
 protected:
  void SetUp() override {
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_enable_ysql) = false;
    MasterTestBase::SetUp();
  }

 public:
  string GetWebserverDir() { return GetTestPath("webserver-docroot"); }

  void TestRegisterDistBroadcastDupPrivate(string use_private_ip, bool only_check_used_host_port);

  Result<TSHeartbeatResponsePB> SendHeartbeat(
      TSToMasterCommonPB common, std::optional<TSRegistrationPB> registration = std::nullopt,
      std::optional<TabletReportPB> report = std::nullopt);

  Result<scoped_refptr<NamespaceInfo>> FindNamespaceByName(
      YQLDatabase db_type, const std::string& name);

  Result<TSHeartbeatResponsePB> SendNewTSRegistrationHeartbeat(
      const std::string& uuid, int64_t instance_seqno);

  // Sends a heartbeat carrying the given per-db local compaction pins for an already-registered ts.
  Result<TSHeartbeatResponsePB> SendYsqlDbOldestPinnedReadTimesHeartbeat(
      const std::string& uuid, int64_t instance_seqno,
      const std::map<PgOid, HybridTime>& pins);

  // The history cutoff this master allows for its own sys catalog tablet.
  docdb::HistoryCutoff SysCatalogAllowedHistoryCutoff();

  // Runs the leader's publish step now, skipping the wait for tserver heartbeats it observes after
  // an election.
  Status PublishYsqlHistoryRetentionPin();

 private:
  // Used by SendNewTSRegistrationHeartbeat to avoid host port collisions.
  uint32_t registered_ts_count_ = 0;
};

TEST_F(MasterTest, TestPingServer) {
  // Ping the server.
  server::PingRequestPB req;
  server::PingResponsePB resp;

  rpc::ProxyCache proxy_cache(client_messenger_.get());
  server::GenericServiceProxy generic_proxy(&proxy_cache, mini_master_->bound_rpc_addr());
  ASSERT_OK(generic_proxy.Ping(req, &resp, ResetAndGetController()));
}

// Masters do not take an active table list, and their scrapes are never filtered by one.
TEST_F(MasterTest, ActiveTableMetricsNotSupported) {
  rpc::ProxyCache proxy_cache(client_messenger_.get());
  tserver::TabletServerServiceProxy proxy(&proxy_cache, mini_master_->bound_rpc_addr());
  tserver::SetActiveTableIdsForMetricsRequestPB req;
  tserver::SetActiveTableIdsForMetricsResponsePB resp;
  req.add_table_ids(kSysCatalogTableId);
  ASSERT_OK(proxy.SetActiveTableIdsForMetrics(req, &resp, ResetAndGetController()));
  ASSERT_TRUE(resp.has_error());
  ASSERT_TRUE(StatusFromPB(resp.error().status()).IsNotSupported())
      << resp.error().DebugString();

  // An opted-in scrape, with an always-export list that matches nothing, still exports the
  // sys catalog table metrics.
  EasyCurl curl;
  faststring buffer;
  ASSERT_OK(curl.FetchURL(
      Format(
          "http://$0/prometheus-metrics?show_help=false&version=v2&apply_table_IDs_filter=true"
          "&table_always_allowlist=NONE",
          yb::ToString(mini_master_->bound_http_addr())),
      &buffer));
  ASSERT_STR_CONTAINS(buffer.ToString(), Format(R"#(table_id="$0")#", kSysCatalogTableId));
}

// Test that shutting down a MiniMaster without starting it does not
// SEGV.
TEST_F(MasterTest, TestShutdownWithoutStart) {
  MiniMaster m(Env::Default(), "/xxxx", AllocateFreePort(), AllocateFreePort(), 0);
  m.Shutdown();
}

TEST_F(MasterTest, TestCallHome) {
  const auto webserver_dir = GetWebserverDir();
  CHECK_OK(env_->CreateDir(webserver_dir));
  TestCallHome<Master, MasterCallHome>(
      webserver_dir, {"masters", "tservers", "tables"}, mini_master_->master());
}

// This tests whether the enabling/disabling of callhome is happening dynamically
// during runtime.
TEST_F(MasterTest, TestCallHomeFlag) {
  const auto webserver_dir = GetWebserverDir();
  CHECK_OK(env_->CreateDir(webserver_dir));
  TestCallHomeFlag<Master, MasterCallHome>(webserver_dir, mini_master_->master());
}

TEST_F(MasterTest, TestGFlagsCallHome) {
  CHECK_OK(env_->CreateDir(GetWebserverDir()));
  TestGFlagsCallHome<Master, MasterCallHome>(mini_master_->master());
}

TEST_F(MasterTest, TestHeartbeatRequestWithEmptyUUID) {
  TSHeartbeatRequestPB req;
  TSHeartbeatResponsePB resp;
  req.mutable_common()->mutable_ts_instance()->set_permanent_uuid("");
  req.mutable_common()->mutable_ts_instance()->set_instance_seqno(1);
  auto status = proxy_heartbeat_->TSHeartbeat(req, &resp, ResetAndGetController());
  ASSERT_FALSE(status.ok());
  ASSERT_STR_CONTAINS(status.message().ToBuffer(), "Recevied Empty UUID");
}

class MasterTestSkipUniverseUuidCheck : public MasterTest {
  void SetUp() override {
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_master_enable_universe_uuid_heartbeat_check) = false;
    MasterTest::SetUp();
  }
};

TEST_F(MasterTestSkipUniverseUuidCheck, TestUniverseUuidUpgrade) {
  // Start the master with FLAGS_master_enable_universe_uuid_heartbeat_check set to false,
  // restart master, and set this flag to true (to simulate autoflag behavior). Ensure that after
  // setting the flag to true, universe_uuid is eventually set.
  master::SysClusterConfigEntryPB config =
      ASSERT_RESULT(mini_master_->catalog_manager().GetClusterConfig());
  ASSERT_EQ(config.universe_uuid(), "");

  ASSERT_OK(mini_master_->Restart(true));

  ANNOTATE_UNPROTECTED_WRITE(FLAGS_master_enable_universe_uuid_heartbeat_check) = true;

  config.Clear();
  ASSERT_OK(WaitFor([this]() {
    auto config_result = mini_master_->catalog_manager().GetClusterConfig();
    if (!config_result.ok()) {
      return false;
    }
    return !config_result->universe_uuid().empty();
  }, MonoDelta::FromSeconds(30), "Wait for universe_uuid set in cluster config"));
}

TEST_F(MasterTest, TestUniverseUuidDisabled) {
  const string kTsUUID = "my-ts-uuid";

  TSToMasterCommonPB common;
  common.mutable_ts_instance()->set_permanent_uuid(kTsUUID);
  common.mutable_ts_instance()->set_instance_seqno(1);

  {
    // Try a heartbeat with an invalid universe_uuid passed into the request. When
    // FLAGS_master_enable_universe_uuid_heartbeat_check is false, the response should still be
    // valid.
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_master_enable_universe_uuid_heartbeat_check) = false;
    TSHeartbeatRequestPB req;
    TSHeartbeatResponsePB resp;
    req.mutable_common()->CopyFrom(common);
    auto fake_uuid = Uuid::Generate();
    req.set_universe_uuid(fake_uuid.ToString());
    ASSERT_OK(proxy_heartbeat_->TSHeartbeat(req, &resp, ResetAndGetController()));
    ASSERT_FALSE(resp.has_error());
  }
}

TEST_F(MasterTest, TestUniverseUuidMismatch) {
  const string kTsUUID = "my-ts-uuid";

  TSToMasterCommonPB common;
  common.mutable_ts_instance()->set_permanent_uuid(kTsUUID);
  common.mutable_ts_instance()->set_instance_seqno(1);

  {
    // Try a heartbeat with an invalid universe_uuid passed into the request.
    TSHeartbeatRequestPB req;
    TSHeartbeatResponsePB resp;
    req.mutable_common()->CopyFrom(common);
    auto fake_uuid = Uuid::Generate();
    req.set_universe_uuid(fake_uuid.ToString());
    auto status = proxy_heartbeat_->TSHeartbeat(req, &resp, ResetAndGetController());
    ASSERT_FALSE(status.ok());
    ASSERT_STR_CONTAINS(status.message().ToBuffer(), "wrong universe_uuid");
  }
}

TEST_F(MasterTest, TestNoUniverseUuid) {
  const string kTsUUID = "my-ts-uuid";

  TSToMasterCommonPB common;
  common.mutable_ts_instance()->set_permanent_uuid(kTsUUID);
  common.mutable_ts_instance()->set_instance_seqno(1);

  SysClusterConfigEntryPB config =
      ASSERT_RESULT(mini_master_->catalog_manager().GetClusterConfig());
  auto universe_uuid = config.universe_uuid();
  ASSERT_NE(universe_uuid, "");
  {
    // Try a heartbeat with no universe_uuid passed into the request.
    TSHeartbeatRequestPB req;
    TSHeartbeatResponsePB resp;
    req.mutable_common()->CopyFrom(common);
    ASSERT_OK(proxy_heartbeat_->TSHeartbeat(req, &resp, ResetAndGetController()));
    // The response should contain the universe_uuid.
    ASSERT_EQ(resp.universe_uuid(), universe_uuid);
    ASSERT_TRUE(resp.has_error());
    ASSERT_EQ(resp.error().code(), MasterErrorPB::INVALID_REQUEST);
  }
}

TEST_F(MasterTest, TestEmptyStringUniverseUuid) {
  const string kTsUUID = "my-ts-uuid";

  TSToMasterCommonPB common;
  common.mutable_ts_instance()->set_permanent_uuid(kTsUUID);
  common.mutable_ts_instance()->set_instance_seqno(1);

  SysClusterConfigEntryPB config =
      ASSERT_RESULT(mini_master_->catalog_manager().GetClusterConfig());
  auto universe_uuid = config.universe_uuid();
  ASSERT_NE(universe_uuid, "");
  {
    // Try a heartbeat with an empty universe_uuid passed into the request.
    TSHeartbeatRequestPB req;
    TSHeartbeatResponsePB resp;
    req.mutable_common()->CopyFrom(common);
    req.set_universe_uuid("");
    ASSERT_OK(proxy_heartbeat_->TSHeartbeat(req, &resp, ResetAndGetController()));
    // The response should contain the universe_uuid, but the response should have an error.
    ASSERT_EQ(resp.universe_uuid(), universe_uuid);
    ASSERT_TRUE(resp.has_error());
    ASSERT_EQ(resp.error().code(), MasterErrorPB::INVALID_REQUEST);
  }
}

TEST_F(MasterTest, TestMatchingUniverseUuid) {
  const string kTsUUID = "my-ts-uuid";

  TSToMasterCommonPB common;
  common.mutable_ts_instance()->set_permanent_uuid(kTsUUID);
  common.mutable_ts_instance()->set_instance_seqno(1);

  SysClusterConfigEntryPB config =
      ASSERT_RESULT(mini_master_->catalog_manager().GetClusterConfig());
  auto universe_uuid = config.universe_uuid();
  ASSERT_NE(universe_uuid, "");
  {
    // Try a heartbeat with the correct universe_uuid passed into the request.
    TSHeartbeatRequestPB req;
    TSHeartbeatResponsePB resp;
    req.mutable_common()->CopyFrom(common);
    req.set_universe_uuid(universe_uuid);
    ASSERT_OK(proxy_heartbeat_->TSHeartbeat(req, &resp, ResetAndGetController()));
    ASSERT_FALSE(resp.has_error());
  }
}

namespace {

// Compares field by field, because protobuf does not guarantee the serialization order of maps.
void AssertPBsEqual(
    const google::protobuf::Message& expected, const google::protobuf::Message& actual) {
  std::string diff;
  ASSERT_TRUE(pb_util::ArePBsEqual(expected, actual, &diff)) << diff;
}

}  // namespace

// Only a TServer whose cluster config version is behind the master's gets the config version,
// replication info, and consumer registry.
TEST_F(MasterTest, HeartbeatClusterConfigVersionGating) {
  auto& catalog_manager = mini_master_->catalog_manager_impl();
  auto cluster_config_info = catalog_manager.ClusterConfig();
  SysClusterConfigEntryPB cluster_config;
  {
    auto l = cluster_config_info->LockForWrite();
    auto& pb = l.mutable_data()->pb;
    pb.set_version(pb.version() + 1);
    pb.mutable_replication_info()->mutable_live_replicas()->set_placement_uuid("live-placement");
    auto& producer = (*pb.mutable_consumer_registry()->mutable_producer_map())["replication-group"];
    producer.set_disable_stream(true);
    auto& stream = (*producer.mutable_stream_map())["stream-1"];
    stream.set_consumer_table_id("consumer-table");
    stream.set_producer_table_id("producer-table");
    (*stream.mutable_consumer_producer_tablet_map())["consumer-tablet"].add_tablets(
        "producer-tablet");
    cluster_config = pb;
    l.Commit();
  }

  TSHeartbeatRequestPB req;
  req.mutable_common()->mutable_ts_instance()->set_permanent_uuid("ts-1");
  for (auto version :
       {cluster_config.version() - 1, cluster_config.version(), cluster_config.version() + 1}) {
    SCOPED_TRACE(version);
    req.set_cluster_config_version(version);
    TSHeartbeatResponsePB resp;
    ASSERT_OK(catalog_manager.FillHeartbeatResponse(req, &resp));
    const bool expect_cluster_config = version < cluster_config.version();
    ASSERT_EQ(resp.has_cluster_config_version(), expect_cluster_config);
    ASSERT_EQ(resp.has_cluster_replication_info(), expect_cluster_config);
    ASSERT_EQ(resp.has_consumer_registry(), expect_cluster_config);
    if (expect_cluster_config) {
      ASSERT_EQ(resp.cluster_config_version(), cluster_config.version());
      ASSERT_NO_FATALS(
          AssertPBsEqual(cluster_config.replication_info(), resp.cluster_replication_info()));
      ASSERT_NO_FATALS(
          AssertPBsEqual(cluster_config.consumer_registry(), resp.consumer_registry()));
    }
  }

  {
    auto l = cluster_config_info->LockForWrite();
    l.mutable_data()->pb.clear_consumer_registry();
    l.Commit();
  }
  req.set_cluster_config_version(cluster_config.version() - 1);
  TSHeartbeatResponsePB resp;
  ASSERT_OK(catalog_manager.FillHeartbeatResponse(req, &resp));
  ASSERT_TRUE(resp.has_cluster_replication_info());
  ASSERT_FALSE(resp.has_consumer_registry());
}

TEST_F(MasterTest, HeartbeatEncryptionRegistryResend) {
  auto& catalog_manager = mini_master_->catalog_manager_impl();
  encryption::UniverseKeyRegistryPB registry;
  registry.set_encryption_enabled(false);
  registry.set_latest_version_id("key-1");
  (*registry.mutable_universe_keys())["key-1"].set_data_key(std::string(32, 'k'));
  {
    auto l = catalog_manager.ClusterConfig()->LockForWrite();
    auto* encryption_info = l.mutable_data()->pb.mutable_encryption_info();
    encryption_info->set_encryption_enabled(false);
    encryption_info->set_universe_key_registry_encoded(registry.SerializeAsString());
    l.Commit();
  }

  TSHeartbeatRequestPB req;
  req.mutable_common()->mutable_ts_instance()->set_permanent_uuid("ts-1");
  req.set_cluster_config_version(ASSERT_RESULT(catalog_manager.GetClusterConfigVersion()));
  const auto check_heartbeat = [&](bool has_registration, bool expect_key_registry) {
    if (has_registration) {
      req.mutable_registration();
    } else {
      req.clear_registration();
    }
    TSHeartbeatResponsePB resp;
    ASSERT_OK(catalog_manager.FillHeartbeatResponse(req, &resp));
    ASSERT_EQ(resp.has_universe_key_registry(), expect_key_registry);
    ASSERT_FALSE(resp.has_cluster_replication_info());
    if (expect_key_registry) {
      ASSERT_NO_FATALS(AssertPBsEqual(registry, resp.universe_key_registry()));
    }
  };

  // First heartbeat from ts-1: the master has not sent it the registry yet.
  ASSERT_NO_FATALS(check_heartbeat(
      /* has_registration= */ false, /* expect_key_registry= */ true));
  // Already sent, and nothing has changed.
  ASSERT_NO_FATALS(check_heartbeat(
      /* has_registration= */ false, /* expect_key_registry= */ false));
  // A heartbeat that carries a registration always gets the registry.
  ASSERT_NO_FATALS(check_heartbeat(
      /* has_registration= */ true, /* expect_key_registry= */ true));
  // The resend happens once.
  ASSERT_NO_FATALS(check_heartbeat(
      /* has_registration= */ false, /* expect_key_registry= */ false));
}

TEST_F(MasterTest, HeartbeatOidInvalidationsAndLeaderBlacklist) {
  auto& catalog_manager = mini_master_->catalog_manager_impl();
  const std::string ts_uuid = "ts-1";
  ASSERT_RESULT(SendNewTSRegistrationHeartbeat(ts_uuid, 1));
  auto ts_desc = ASSERT_RESULT(mini_master_->ts_manager().LookupTSByUUID(ts_uuid));
  {
    auto l = catalog_manager.ClusterConfig()->LockForWrite();
    auto& pb = l.mutable_data()->pb;
    pb.set_oid_cache_invalidations_count(42);
    *pb.mutable_leader_blacklist()->add_hosts() =
        ts_desc->GetRegistration().private_rpc_addresses(0);
    l.Commit();
  }
  ts_desc->inc_pending_leader_drain_notification();

  TSHeartbeatRequestPB req;
  *req.mutable_common()->mutable_ts_instance() = ts_desc->GetNodeInstancePB();
  req.set_universe_uuid(ASSERT_RESULT(catalog_manager.GetClusterConfigUuids()).universe_uuid);
  const auto send = [&]() -> Result<TSHeartbeatResponsePB> {
    TSHeartbeatResponsePB resp;
    RETURN_NOT_OK(proxy_heartbeat_->TSHeartbeat(req, &resp, ResetAndGetController()));
    SCHECK(!resp.has_error(), IllegalState, resp.ShortDebugString());
    return resp;
  };

  ANNOTATE_UNPROTECTED_WRITE(FLAGS_skip_fields_moved_to_xcluster_guarded_info) = false;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_send_leader_blacklisted_tservers_on_heartbeat) = true;
  req.set_leader_count(1);
  auto resp = ASSERT_RESULT(send());
  ASSERT_EQ(resp.deprecated_oid_cache_invalidations_count(), 42);
  ASSERT_EQ(resp.leader_blacklisted_tservers_with_no_leaders_size(), 0);
  ASSERT_TRUE(ts_desc->pending_leader_drain_notification());

  ANNOTATE_UNPROTECTED_WRITE(FLAGS_skip_fields_moved_to_xcluster_guarded_info) = true;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_send_leader_blacklisted_tservers_on_heartbeat) = false;
  req.set_leader_count(0);
  resp = ASSERT_RESULT(send());
  ASSERT_FALSE(resp.has_deprecated_oid_cache_invalidations_count());
  ASSERT_EQ(resp.leader_blacklisted_tservers_with_no_leaders_size(), 0);
  ASSERT_TRUE(ts_desc->pending_leader_drain_notification());

  ANNOTATE_UNPROTECTED_WRITE(FLAGS_send_leader_blacklisted_tservers_on_heartbeat) = true;
  resp = ASSERT_RESULT(send());
  ASSERT_EQ(resp.leader_blacklisted_tservers_with_no_leaders_size(), 1);
  ASSERT_EQ(resp.leader_blacklisted_tservers_with_no_leaders(0), ts_uuid);
  ASSERT_FALSE(ts_desc->pending_leader_drain_notification());
  resp = ASSERT_RESULT(send());
  ASSERT_EQ(resp.leader_blacklisted_tservers_with_no_leaders_size(), 0);
}

class MasterHeartbeatResponseTest : public MasterTest, public ::testing::WithParamInterface<bool> {
 protected:
  void SetUp() override {
    ASSERT_NO_FATALS(MasterTest::SetUp());
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_skip_fields_moved_to_xcluster_guarded_info) =
        SkipFieldsMovedToGuardedInfo();

    universe_key_registry_.set_latest_version_id("key-1");
    (*universe_key_registry_.mutable_universe_keys())["key-1"].set_data_key(std::string(32, 'k'));
    {
      auto l = mini_master_->catalog_manager_impl().ClusterConfig()->LockForWrite();
      auto& pb = l.mutable_data()->pb;
      pb.set_version(pb.version() + 1);
      pb.set_oid_cache_invalidations_count(42);
      pb.mutable_replication_info()->mutable_live_replicas()->set_placement_uuid("live-placement");
      (*pb.mutable_consumer_registry()->mutable_producer_map())["replication-group"]
          .set_disable_stream(true);
      auto* encryption_info = pb.mutable_encryption_info();
      encryption_info->set_encryption_enabled(false);
      encryption_info->set_universe_key_registry_encoded(
          universe_key_registry_.SerializeAsString());
      cluster_config_ = pb;
      l.Commit();
    }
    heartbeat_req_.mutable_common()->mutable_ts_instance()->set_permanent_uuid("ts-1");
    heartbeat_req_.mutable_common()->mutable_ts_instance()->set_instance_seqno(1);
    heartbeat_req_.set_universe_uuid(cluster_config_.universe_uuid());
    heartbeat_req_.set_cluster_config_version(cluster_config_.version() - 1);
  }

  bool SkipFieldsMovedToGuardedInfo() const { return GetParam(); }

  void AddRegistration() {
    auto* registration = heartbeat_req_.mutable_registration();
    *registration->mutable_common()->add_private_rpc_addresses() =
        MakeHostPortPB("ts.example.com", 9100);
    registration->mutable_resources();
  }

  Status SendRequest(TSHeartbeatResponsePB* resp) {
    resp->Clear();
    return proxy_heartbeat_->TSHeartbeat(heartbeat_req_, resp, ResetAndGetController());
  }

  // The Check* helpers list fields in master_heartbeat.proto order.
  void CheckInitialPayloads(
      const TSHeartbeatResponsePB& resp, bool expect_cluster_config, bool expect_key_registry) {
    ASSERT_EQ(resp.master_instance().permanent_uuid(), mini_master_->permanent_uuid());
    ASSERT_TRUE(resp.leader_master());
    ASSERT_EQ(resp.has_cluster_uuid(), heartbeat_req_.has_registration());
    if (heartbeat_req_.has_registration()) {
      ASSERT_EQ(resp.cluster_uuid(), cluster_config_.cluster_uuid());
    }
    ASSERT_EQ(resp.has_universe_key_registry(), expect_key_registry);
    if (expect_key_registry) {
      ASSERT_NO_FATALS(AssertPBsEqual(universe_key_registry_, resp.universe_key_registry()));
    }
    ASSERT_EQ(resp.has_consumer_registry(), expect_cluster_config);
    ASSERT_EQ(resp.has_cluster_config_version(), expect_cluster_config);
    if (expect_cluster_config) {
      ASSERT_NO_FATALS(
          AssertPBsEqual(cluster_config_.consumer_registry(), resp.consumer_registry()));
      ASSERT_EQ(resp.cluster_config_version(), cluster_config_.version());
    }
    ASSERT_TRUE(resp.has_snapshots_info());
    ASSERT_EQ(resp.has_deprecated_xcluster_heartbeat_info(), !SkipFieldsMovedToGuardedInfo());
    ASSERT_EQ(resp.has_cluster_replication_info(), expect_cluster_config);
    if (expect_cluster_config) {
      ASSERT_NO_FATALS(
          AssertPBsEqual(cluster_config_.replication_info(), resp.cluster_replication_info()));
    }
  }

  void CheckNoInitialPayloads(const TSHeartbeatResponsePB& resp) {
    ASSERT_FALSE(resp.has_cluster_uuid());
    ASSERT_FALSE(resp.has_universe_key_registry());
    ASSERT_FALSE(resp.has_consumer_registry());
    ASSERT_FALSE(resp.has_cluster_config_version());
    ASSERT_FALSE(resp.has_snapshots_info());
    ASSERT_FALSE(resp.has_deprecated_xcluster_heartbeat_info());
    ASSERT_FALSE(resp.has_cluster_replication_info());
  }

  void CheckNoPostRegistrationFields(const TSHeartbeatResponsePB& resp) {
    ASSERT_FALSE(resp.has_tablet_report());
    ASSERT_EQ(resp.tservers_size(), 0);
    ASSERT_FALSE(resp.has_ysql_catalog_version());
    ASSERT_FALSE(resp.has_db_catalog_version_data());
    ASSERT_FALSE(resp.has_tablet_report_limit());
    ASSERT_FALSE(resp.has_transaction_tables_version());
    ASSERT_FALSE(resp.has_auto_flags_config());
    ASSERT_FALSE(resp.has_deprecated_oid_cache_invalidations_count());
    ASSERT_EQ(resp.leader_blacklisted_tservers_with_no_leaders_size(), 0);
    ASSERT_FALSE(resp.has_xcluster_guarded_info());
    ASSERT_FALSE(resp.has_xcluster_guarded_lease_duration_ms());
  }

  SysClusterConfigEntryPB cluster_config_;
  encryption::UniverseKeyRegistryPB universe_key_registry_;
  TSHeartbeatRequestPB heartbeat_req_;
};

INSTANTIATE_TEST_CASE_P(GuardedInfo, MasterHeartbeatResponseTest, ::testing::Bool());

TEST_P(MasterHeartbeatResponseTest, RegistrationRequired) {
  const auto check_reregister_response = [this](
      int32_t tserver_config_version, bool expect_key_registry) {
    heartbeat_req_.set_cluster_config_version(tserver_config_version);
    TSHeartbeatResponsePB resp;
    ASSERT_OK(SendRequest(&resp));
    ASSERT_FALSE(resp.has_error());
    ASSERT_TRUE(resp.needs_reregister());
    ASSERT_TRUE(resp.needs_full_tablet_report());
    ASSERT_NO_FATALS(CheckInitialPayloads(
        resp, tserver_config_version < cluster_config_.version(), expect_key_registry));
    ASSERT_NO_FATALS(CheckNoPostRegistrationFields(resp));
  };
  const auto stale_version = cluster_config_.version() - 1;
  const auto current_version = cluster_config_.version();

  // Unknown UUID. The master sends the key registry on the first heartbeat from a UUID.
  heartbeat_req_.mutable_common()->mutable_ts_instance()->set_permanent_uuid("unknown-ts");
  ASSERT_NO_FATALS(check_reregister_response(stale_version, /* expect_key_registry= */ true));
  ASSERT_NO_FATALS(check_reregister_response(current_version, /* expect_key_registry= */ false));

  // Known UUID with a mismatched instance sequence. Registering it already sent the key registry.
  ASSERT_RESULT(SendNewTSRegistrationHeartbeat("registered-ts", 2));
  heartbeat_req_.mutable_common()->mutable_ts_instance()->set_permanent_uuid("registered-ts");
  ASSERT_NO_FATALS(check_reregister_response(stale_version, /* expect_key_registry= */ false));
  ASSERT_NO_FATALS(check_reregister_response(current_version, /* expect_key_registry= */ false));
}

TEST_P(MasterHeartbeatResponseTest, RegistrationHostPortCollision) {
  ASSERT_RESULT(SendNewTSRegistrationHeartbeat("existing-ts", 2));
  auto desc = ASSERT_RESULT(mini_master_->ts_manager().LookupTSByUUID("existing-ts"));
  *heartbeat_req_.mutable_registration() = desc->GetTSRegistrationPB();
  for (auto version : {cluster_config_.version() - 1, cluster_config_.version()}) {
    SCOPED_TRACE(version);
    heartbeat_req_.set_cluster_config_version(version);
    TSHeartbeatResponsePB resp;
    ASSERT_OK(SendRequest(&resp));
    ASSERT_FALSE(resp.has_error());
    ASSERT_TRUE(resp.needs_reregister());
    ASSERT_TRUE(resp.needs_full_tablet_report());
    // The request carries a registration, so every response gets the key registry.
    ASSERT_NO_FATALS(CheckInitialPayloads(
        resp, version < cluster_config_.version(), /* expect_key_registry= */ true));
    ASSERT_NO_FATALS(CheckNoPostRegistrationFields(resp));
  }
  ASSERT_NOK(mini_master_->ts_manager().LookupTSByUUID("ts-1"));
}

TEST_P(MasterHeartbeatResponseTest, IncompatibleTServerVersion) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_enable_ysql) = true;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_skip_tserver_version_checks) = false;
  AddRegistration();
  heartbeat_req_.mutable_registration()->mutable_version_info()->set_ysql_major_version(0);
  TSHeartbeatResponsePB resp;
  ASSERT_OK(SendRequest(&resp));
  ASSERT_TRUE(resp.has_error());
  ASSERT_EQ(resp.error().code(), MasterErrorPB::INTERNAL_ERROR);
  ASSERT_STR_CONTAINS(resp.error().status().message(), "does not match the cluster version");
  ASSERT_TRUE(resp.is_fatal_error());
  ASSERT_FALSE(resp.has_needs_reregister());
  ASSERT_NO_FATALS(CheckInitialPayloads(
      resp, /* expect_cluster_config= */ true, /* expect_key_registry= */ true));
  ASSERT_NO_FATALS(CheckNoPostRegistrationFields(resp));
  ASSERT_NOK(mini_master_->ts_manager().LookupTSByUUID("ts-1"));
}

TEST_P(MasterHeartbeatResponseTest, UniverseErrorsPrecedePayloads) {
  AddRegistration();
  for (bool set_empty : {false, true}) {
    if (set_empty) {
      heartbeat_req_.set_universe_uuid("");
    } else {
      heartbeat_req_.clear_universe_uuid();
    }
    TSHeartbeatResponsePB resp;
    ASSERT_OK(SendRequest(&resp));
    ASSERT_TRUE(resp.has_error());
    ASSERT_EQ(resp.error().code(), MasterErrorPB::INVALID_REQUEST);
    ASSERT_EQ(resp.universe_uuid(), cluster_config_.universe_uuid());
    ASSERT_NO_FATALS(CheckNoInitialPayloads(resp));
    ASSERT_NO_FATALS(CheckNoPostRegistrationFields(resp));
  }

  ASSERT_OK(SET_FLAG(TEST_master_universe_uuid, "00000000-0000-0000-0000-000000000000"));
  heartbeat_req_.set_universe_uuid(cluster_config_.universe_uuid());
  TSHeartbeatResponsePB resp;
  ASSERT_OK(SendRequest(&resp));
  ASSERT_TRUE(resp.has_error());
  ASSERT_EQ(resp.error().code(), MasterErrorPB::INVALID_CLUSTER_CONFIG);
  ASSERT_FALSE(resp.has_universe_uuid());
  ASSERT_NO_FATALS(CheckNoInitialPayloads(resp));
  ASSERT_NO_FATALS(CheckNoPostRegistrationFields(resp));
}

TEST_P(MasterHeartbeatResponseTest, InvalidUniverseRpcFailure) {
  AddRegistration();
  // Unlike the nil UUIDs in UniverseErrorsPrecedePayloads, these fail the RPC itself instead of
  // setting resp.error(). The master has already set leader_master and master_instance in resp,
  // and the failed RPC must not carry them.
  for (const auto& [universe_uuid, expected_error] : {
           std::pair{std::string("not-a-uuid"), "Couldn't read Uuid from string"},
           std::pair{Uuid::Generate().ToString(), "Received wrong universe_uuid"}}) {
    SCOPED_TRACE(universe_uuid);
    heartbeat_req_.set_universe_uuid(universe_uuid);
    TSHeartbeatResponsePB resp;
    ASSERT_NOK_STR_CONTAINS(SendRequest(&resp), expected_error);
    ASSERT_EQ(resp.ByteSizeLong(), 0);
  }
  ASSERT_NOK(mini_master_->ts_manager().LookupTSByUUID("ts-1"));
}

TEST_P(MasterHeartbeatResponseTest, MissingUniverseKeyOmitsRegistry) {
  {
    auto l = mini_master_->catalog_manager_impl().ClusterConfig()->LockForWrite();
    auto* encryption_info = l.mutable_data()->pb.mutable_encryption_info();
    encryption_info->set_encryption_enabled(true);
    encryption_info->set_key_in_memory(true);
    encryption_info->set_latest_version_id("unavailable-key");
    l.Commit();
  }
  TSHeartbeatResponsePB resp;
  ASSERT_OK(SendRequest(&resp));
  ASSERT_FALSE(resp.has_error());
  ASSERT_TRUE(resp.needs_reregister());
  ASSERT_NO_FATALS(CheckInitialPayloads(
      resp, /* expect_cluster_config= */ true, /* expect_key_registry= */ false));
  ASSERT_NO_FATALS(CheckNoPostRegistrationFields(resp));
}

TEST_P(MasterHeartbeatResponseTest, EncryptionFailureDoesNotSendPartialResponse) {
  {
    auto l = mini_master_->catalog_manager_impl().ClusterConfig()->LockForWrite();
    l.mutable_data()->pb.mutable_encryption_info()->set_universe_key_registry_encoded("\x80");
    l.Commit();
  }
  AddRegistration();
  TSHeartbeatResponsePB resp;
  ASSERT_NOK_STR_CONTAINS(SendRequest(&resp), "Error parsing msg");
  // Cluster-config fields may already be filled server-side, but RespondFailure sends no payload.
  ASSERT_EQ(resp.ByteSizeLong(), 0);
  ASSERT_NOK(mini_master_->ts_manager().LookupTSByUUID("ts-1"));
}

TEST_P(MasterHeartbeatResponseTest, RegistrationWriteFailureDoesNotSendPartialResponse) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_persist_tserver_registry) = true;
  AddRegistration();
  auto restore_flag = ScopeExit([] {
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_sys_catalog_write_rejection_percentage) = 0;
  });
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_sys_catalog_write_rejection_percentage) = 100;
  TSHeartbeatResponsePB resp;
  ASSERT_NOK_STR_CONTAINS(SendRequest(&resp), "Injected random failure for testing");
  ASSERT_EQ(resp.ByteSizeLong(), 0);
  ASSERT_NOK(mini_master_->ts_manager().LookupTSByUUID("ts-1"));
}

TEST_F(MasterTest, TestRegisterAndHeartbeat) {
  const char *kTsUUID = "my-ts-uuid";

  TSToMasterCommonPB common;
  common.mutable_ts_instance()->set_permanent_uuid(kTsUUID);
  common.mutable_ts_instance()->set_instance_seqno(1);

  SysClusterConfigEntryPB config =
      ASSERT_RESULT(mini_master_->catalog_manager().GetClusterConfig());
  auto universe_uuid = config.universe_uuid();

  // Try a heartbeat. The server hasn't heard of us, so should ask us to re-register.
  {
    TSHeartbeatRequestPB req;
    TSHeartbeatResponsePB resp;
    req.mutable_common()->CopyFrom(common);
    req.set_universe_uuid(universe_uuid);
    ASSERT_OK(proxy_heartbeat_->TSHeartbeat(req, &resp, ResetAndGetController()));

    ASSERT_TRUE(resp.needs_reregister());
    ASSERT_TRUE(resp.needs_full_tablet_report());
  }

  auto descs = mini_master_->master()->ts_manager()->GetAllDescriptors();
  ASSERT_EQ(0, descs.size()) << "Should not have registered anything";

  auto ts_desc_result = mini_master_->master()->ts_manager()->LookupTSByUUID(kTsUUID);
  ASSERT_NOK(ts_desc_result);
  ASSERT_TRUE(ts_desc_result.status().IsNotFound()) << "status is: " << ts_desc_result.status();

  // Register the fake TS, without sending any tablet report.
  TSRegistrationPB fake_reg;
  *fake_reg.mutable_common()->add_private_rpc_addresses() = MakeHostPortPB("localhost", 1000);
  *fake_reg.mutable_common()->add_http_addresses() = MakeHostPortPB("localhost", 2000);
  *fake_reg.mutable_resources() = master::ResourcesPB();

  {
    TSHeartbeatRequestPB req;
    TSHeartbeatResponsePB resp;
    req.mutable_common()->CopyFrom(common);
    req.mutable_registration()->CopyFrom(fake_reg);
    req.set_universe_uuid(universe_uuid);
    ASSERT_OK(proxy_heartbeat_->TSHeartbeat(req, &resp, ResetAndGetController()));

    ASSERT_FALSE(resp.needs_reregister());
    ASSERT_TRUE(resp.needs_full_tablet_report());
    ASSERT_TRUE(resp.has_tablet_report_limit());
    ASSERT_EQ(resp.cluster_uuid(), config.cluster_uuid());
  }

  descs = mini_master_->master()->ts_manager()->GetAllDescriptors();
  ASSERT_EQ(1, descs.size()) << "Should have registered the TS";
  auto reg = descs[0]->GetTSRegistrationPB();
  ASSERT_EQ(fake_reg.DebugString(), reg.DebugString())
      << "Master got different registration";

  auto ts_desc = ASSERT_RESULT(mini_master_->master()->ts_manager()->LookupTSByUUID(kTsUUID));
  ASSERT_EQ(ts_desc, descs[0]);

  // If the tablet server somehow lost the response to its registration RPC, it would
  // attempt to register again. In that case, we shouldn't reject it -- we should
  // just respond the same.
  {
    TSHeartbeatRequestPB req;
    TSHeartbeatResponsePB resp;
    req.mutable_common()->CopyFrom(common);
    req.mutable_registration()->CopyFrom(fake_reg);
    req.set_universe_uuid(universe_uuid);
    ASSERT_OK(proxy_heartbeat_->TSHeartbeat(req, &resp, ResetAndGetController()));

    ASSERT_FALSE(resp.needs_reregister());
    ASSERT_TRUE(resp.needs_full_tablet_report());
    ASSERT_TRUE(resp.has_tablet_report_limit());
  }

  // Now begin sending full tablet report
  {
    TSHeartbeatRequestPB req;
    TSHeartbeatResponsePB resp;
    req.mutable_common()->CopyFrom(common);
    req.set_universe_uuid(universe_uuid);
    TabletReportPB* tr = req.mutable_tablet_report();
    tr->set_is_incremental(false);
    tr->set_sequence_number(0);
    tr->set_remaining_tablet_count(1);
    ASSERT_OK(proxy_heartbeat_->TSHeartbeat(req, &resp, ResetAndGetController()));

    ASSERT_FALSE(resp.needs_reregister());
    ASSERT_FALSE(resp.needs_full_tablet_report());
  }

  // ...and finish the full tablet report.
  {
    TSHeartbeatRequestPB req;
    TSHeartbeatResponsePB resp;
    req.mutable_common()->CopyFrom(common);
    req.set_universe_uuid(universe_uuid);
    TabletReportPB* tr = req.mutable_tablet_report();
    tr->set_is_incremental(false);
    tr->set_sequence_number(0);
    tr->set_remaining_tablet_count(0);
    ASSERT_OK(proxy_heartbeat_->TSHeartbeat(req, &resp, ResetAndGetController()));

    ASSERT_FALSE(resp.needs_reregister());
    ASSERT_FALSE(resp.needs_full_tablet_report());
  }

  descs = mini_master_->master()->ts_manager()->GetAllDescriptors();
  ASSERT_EQ(1, descs.size()) << "Should still only have one TS registered";

  ts_desc = ASSERT_RESULT(mini_master_->master()->ts_manager()->LookupTSByUUID(kTsUUID));
  ASSERT_EQ(ts_desc, descs[0]);

  // Ensure that the ListTabletServers shows the faked server.
  {
    auto resp = ASSERT_RESULT(cluster_client_->ListTabletServers());
    LOG(INFO) << resp.DebugString();
    ASSERT_EQ(1, resp.servers_size());
    ASSERT_EQ("my-ts-uuid", resp.servers(0).instance_id().permanent_uuid());
    ASSERT_EQ(1, resp.servers(0).instance_id().instance_seqno());
  }
}

void MasterTest::TestRegisterDistBroadcastDupPrivate(
    string use_private_ip, bool only_check_used_host_port) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_use_private_ip) = use_private_ip;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_master_register_ts_check_desired_host_port) =
      only_check_used_host_port;
  const std::vector<std::string> tsUUIDs = { "ts1-uuid", "ts2-uuid", "ts3-uuid", "ts4-uuid" };
  std::vector<TSToMasterCommonPB> commons(tsUUIDs.size());

  // ts1 - ts2 => distinct cloud, region and zone.
  // ts1 - ts3 => same cloud, region with distinct zone.
  // ts1 - ts4 => same cloud with distinct region.
  std::vector<CloudInfoPB> cloud_infos(tsUUIDs.size());
  auto& cloud_info_ts1 = cloud_infos[0];
  *cloud_info_ts1.mutable_placement_cloud() = "cloud-xyz";
  *cloud_info_ts1.mutable_placement_region() = "region-xyz";
  *cloud_info_ts1.mutable_placement_zone() = "zone-xyz";
  auto& cloud_info_ts2 = cloud_infos[1];
  *cloud_info_ts2.mutable_placement_cloud() = "cloud-abc";
  *cloud_info_ts2.mutable_placement_region() = "region-abc";
  *cloud_info_ts2.mutable_placement_zone() = "zone-abc";
  auto& cloud_info_ts3 = cloud_infos[2];
  *cloud_info_ts3.mutable_placement_cloud() = "cloud-xyz";
  *cloud_info_ts3.mutable_placement_region() = "region-xyz";
  *cloud_info_ts3.mutable_placement_zone() = "zone-pqr";
  auto& cloud_info_ts4 = cloud_infos[3];
  *cloud_info_ts4.mutable_placement_cloud() = "cloud-xyz";
  *cloud_info_ts4.mutable_placement_region() = "region-pqr";
  *cloud_info_ts4.mutable_placement_zone() = "zone-anything";

  SysClusterConfigEntryPB config =
      ASSERT_RESULT(mini_master_->catalog_manager().GetClusterConfig());
  auto universe_uuid = config.universe_uuid();

  // Try heartbeat from all the tservers. The master hasn't heard of them, so should ask them to
  // re-register.
  for (size_t i = 0; i < tsUUIDs.size(); i++) {
    commons[i].mutable_ts_instance()->set_permanent_uuid(tsUUIDs[i]);
    commons[i].mutable_ts_instance()->set_instance_seqno(1);

    TSHeartbeatRequestPB req;
    TSHeartbeatResponsePB resp;
    req.mutable_common()->CopyFrom(commons[i]);
    req.set_universe_uuid(universe_uuid);
    ASSERT_OK(proxy_heartbeat_->TSHeartbeat(req, &resp, ResetAndGetController()));

    ASSERT_TRUE(resp.needs_reregister());
    ASSERT_TRUE(resp.needs_full_tablet_report());
  }

  ASSERT_EQ(mini_master_->master()->ts_manager()->NumDescriptors(), 0)
      << "Should not have registered anything";

  shared_ptr<TSDescriptor> ts_desc;
  for (auto& uuid : tsUUIDs) {
    auto result = mini_master_->master()->ts_manager()->LookupTSByUUID(uuid);
    ASSERT_NOK(result);
    ASSERT_TRUE(result.status().IsNotFound()) << "status is: " << result.status();
  }

  // Each tserver will have a distinct broadcast address but the same private_rpc_address.
  std::vector<TSRegistrationPB> fake_regs(tsUUIDs.size());
  for (size_t i = 0; i < tsUUIDs.size(); i++) {
    *fake_regs[i].mutable_common()->add_private_rpc_addresses() = MakeHostPortPB("localhost", 1000);
    *fake_regs[i].mutable_common()->add_broadcast_addresses() =
        MakeHostPortPB(Format("111.111.111.11$0", i), 2000);
    *fake_regs[i].mutable_common()->add_http_addresses() = MakeHostPortPB("localhost", 3000);
    *fake_regs[i].mutable_common()->mutable_cloud_info() = cloud_infos[i];
  }

  std::set<string> expected_registration_uuids;
  if (only_check_used_host_port) {
    if (use_private_ip == "cloud") {
      // ts-3 and ts-4 will fail since they share cloud with ts-1.
      expected_registration_uuids = { tsUUIDs[0], tsUUIDs[1] };
    } else if (use_private_ip == "region") {
      // ts-3 fails since it shares region with ts-1.
      expected_registration_uuids = { tsUUIDs[0], tsUUIDs[1], tsUUIDs[3] };
    } else {
      expected_registration_uuids.insert(tsUUIDs.begin(), tsUUIDs.end());
    }
  } else {
    expected_registration_uuids = { tsUUIDs[0] };
  }

  // Register the fake TServers.
  {
    for (size_t i = 0; i < tsUUIDs.size(); i++) {
      TSHeartbeatRequestPB req;
      TSHeartbeatResponsePB resp;
      req.mutable_common()->CopyFrom(commons[i]);
      req.set_universe_uuid(universe_uuid);
      req.mutable_registration()->CopyFrom(fake_regs[i]);

      ASSERT_OK(proxy_heartbeat_->TSHeartbeat(req, &resp, ResetAndGetController()));
      if (expected_registration_uuids.find(tsUUIDs[i]) == expected_registration_uuids.end()) {
        ASSERT_TRUE(resp.needs_reregister());
      } else {
        ASSERT_FALSE(resp.needs_reregister());
      }
    }
  }

  ASSERT_EQ(
      mini_master_->master()->ts_manager()->NumDescriptors(), expected_registration_uuids.size())
      << "Should have registered the expected number of TServers";

  // Ensure that the ListTabletServers shows the faked servers.
  {
    auto resp = ASSERT_RESULT(cluster_client_->ListTabletServers());
    LOG(INFO) << resp.DebugString();
    ASSERT_EQ(expected_registration_uuids.size(), resp.servers_size());

    // Assert that expected UUIDs are present in the response.
    std::unordered_set<std::string> uuids_res;
    for (auto i = 0; i < resp.servers_size(); i++) {
      uuids_res.insert(resp.servers(i).instance_id().permanent_uuid());
    }
    for (auto& uuid : expected_registration_uuids) {
      ASSERT_TRUE(uuids_res.contains(uuid));
    }
  }
}

TEST_F(MasterTest, TestRegisterDistBroadcastDupPrivateUsePrivateIpNeverCheckUsed) {
  TestRegisterDistBroadcastDupPrivate(
      /*use_private_ip*/ "never", /*only_check_used_host_port*/ true);
}

TEST_F(MasterTest, TestRegisterDistBroadcastDupPrivateUsePrivateIpNeverCheckAll) {
  TestRegisterDistBroadcastDupPrivate(
      /*use_private_ip*/ "never", /*only_check_used_host_port*/ false);
}

TEST_F(MasterTest, TestRegisterDistBroadcastDupPrivateUsePrivateIpCloudCheckUsed) {
  TestRegisterDistBroadcastDupPrivate(
      /*use_private_ip*/ "cloud", /*only_check_used_host_port*/ true);
}

TEST_F(MasterTest, TestRegisterDistBroadcastDupPrivateUsePrivateIpCloudCheckAll) {
  TestRegisterDistBroadcastDupPrivate(
      /*use_private_ip*/ "cloud", /*only_check_used_host_port*/ false);
}

TEST_F(MasterTest, TestRegisterDistBroadcastDupPrivateUsePrivateIpRegionCheckUsed) {
  TestRegisterDistBroadcastDupPrivate(
      /*use_private_ip*/ "region", /*only_check_used_host_port*/ true);
}

TEST_F(MasterTest, TestRegisterDistBroadcastDupPrivateUsePrivateIpRegionCheckAll) {
  TestRegisterDistBroadcastDupPrivate(
      /*use_private_ip*/ "region", /*only_check_used_host_port*/ false);
}

TEST_F(MasterTest, TestReRegisterRemovedUUID) {
  // When a tserver's disk is wiped and the process restarted, the tserver comes back with a
  // different uuid. If a quorum is broken by a majority of tservers failing in this way, one
  // strategy to repair the quorum is to reset the wiped tservers with their original uuids.
  // However this requires the master to re-register a tserver with a uuid it has seen before and
  // rejected due to seeing a later sequence number from the same node. This test verifies the
  // master process can handle re-registering tservers with uuids it has previously removed.
  const std::string first_uuid = "uuid1";
  const std::string second_uuid = "uuid2";
  int seqno = 1;
  auto descs = mini_master_->master()->ts_manager()->GetAllDescriptors();
  EXPECT_EQ(descs.size(), 0);
  TSToMasterCommonPB original_common;
  TSRegistrationPB registration;
  original_common.mutable_ts_instance()->set_permanent_uuid(first_uuid);
  original_common.mutable_ts_instance()->set_instance_seqno(seqno++);
  *registration.mutable_common()->add_private_rpc_addresses() = MakeHostPortPB("localhost", 1000);
  *registration.mutable_common()->add_broadcast_addresses() = MakeHostPortPB("localhost", 1000);
  *registration.mutable_common()->add_http_addresses() = MakeHostPortPB("localhost", 2000);
  *registration.mutable_common()->mutable_cloud_info() = MakeCloudInfoPB("cloud", "region", "zone");
  auto resp = ASSERT_RESULT(SendHeartbeat(original_common, registration));
  EXPECT_FALSE(resp.needs_reregister());

  descs = mini_master_->master()->ts_manager()->GetAllDescriptors();
  ASSERT_EQ(descs.size(), 1);
  auto original_desc = descs[0];

  auto new_common = original_common;
  new_common.mutable_ts_instance()->set_permanent_uuid(second_uuid);
  new_common.mutable_ts_instance()->set_instance_seqno(seqno++);
  resp = ASSERT_RESULT(SendHeartbeat(new_common, registration));
  EXPECT_FALSE(resp.needs_reregister());
  descs = mini_master_->master()->ts_manager()->GetAllDescriptors();
  // This function filters out descriptors of removed tservers so we still expect just 1 descriptor.
  ASSERT_EQ(descs.size(), 1);
  auto new_desc = descs[0];
  EXPECT_EQ(new_desc->permanent_uuid(), second_uuid);
  EXPECT_TRUE(original_desc->IsReplaced());

  auto updated_original_common = original_common;
  updated_original_common.mutable_ts_instance()->set_instance_seqno(seqno++);
  resp = ASSERT_RESULT(SendHeartbeat(updated_original_common, registration));
  EXPECT_FALSE(resp.needs_reregister());

  descs = mini_master_->master()->ts_manager()->GetAllDescriptors();
  ASSERT_EQ(descs.size(), 1);
  EXPECT_EQ(descs[0]->permanent_uuid(), first_uuid);
  EXPECT_TRUE(new_desc->IsReplaced());
}

TEST_F(MasterTest, TestRegistrationThroughHeartbeatPersisted) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_persist_tserver_registry) = true;
  TSToMasterCommonPB common;
  TSRegistrationPB registration;
  const std::string kUUID = "uuid";
  common.mutable_ts_instance()->set_permanent_uuid(kUUID);
  common.mutable_ts_instance()->set_instance_seqno(0);
  *registration.mutable_common()->add_broadcast_addresses() = MakeHostPortPB("localhost", 1000);
  *registration.mutable_common()->mutable_cloud_info() = MakeCloudInfoPB("cloud", "region", "zone");
  ASSERT_RESULT(SendHeartbeat(common, registration));
  auto list_resp = ASSERT_RESULT(cluster_client_->ListLiveTabletServers());
  ASSERT_EQ(list_resp.servers_size(), 1);
  ASSERT_EQ(list_resp.servers(0).instance_id().permanent_uuid(), kUUID);

  // Restart the master to verify the registration was persisted.
  ASSERT_OK(mini_master_->Restart(true));
  list_resp = ASSERT_RESULT(cluster_client_->ListLiveTabletServers());
  ASSERT_EQ(list_resp.servers_size(), 1);
  ASSERT_EQ(list_resp.servers(0).instance_id().permanent_uuid(), kUUID);
}

TEST_F(MasterTest, TestUnresponsiveMarkingPersisted) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_persist_tserver_registry) = true;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_tserver_unresponsive_timeout_ms) = 3000;
  TSToMasterCommonPB common;
  TSRegistrationPB registration;
  const std::string kUUID = "uuid";
  common.mutable_ts_instance()->set_permanent_uuid(kUUID);
  common.mutable_ts_instance()->set_instance_seqno(0);
  *registration.mutable_common()->add_broadcast_addresses() = MakeHostPortPB("localhost", 1000);
  *registration.mutable_common()->mutable_cloud_info() = MakeCloudInfoPB("cloud", "region", "zone");
  ASSERT_RESULT(SendHeartbeat(common, registration));
  auto list_resp = ASSERT_RESULT(cluster_client_->ListLiveTabletServers());
  ASSERT_EQ(list_resp.servers_size(), 1);
  ASSERT_EQ(list_resp.servers(0).instance_id().permanent_uuid(), kUUID);

  ASSERT_OK(WaitFor([this]() -> Result<bool> {
    auto resp = VERIFY_RESULT(cluster_client_->ListLiveTabletServers());
    return resp.servers_size() == 0;
  }, MonoDelta::FromSeconds(30), "Tablet server never marked unresponsive"));
  // Restart the master to verify marking the tserver as unresponsive was persisted.
  ASSERT_OK(mini_master_->Restart(true));
  list_resp = ASSERT_RESULT(cluster_client_->ListLiveTabletServers());
  ASSERT_EQ(list_resp.servers_size(), 0);
}

TEST_F(MasterTest, TestHeartbeatFromRegisteredTSPersisted) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_persist_tserver_registry) = true;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_tserver_unresponsive_timeout_ms) = 3000;
  TSToMasterCommonPB common;
  TSRegistrationPB registration;
  const std::string kUUID = "uuid";
  common.mutable_ts_instance()->set_permanent_uuid(kUUID);
  common.mutable_ts_instance()->set_instance_seqno(0);
  *registration.mutable_common()->add_broadcast_addresses() = MakeHostPortPB("localhost", 1000);
  *registration.mutable_common()->mutable_cloud_info() = MakeCloudInfoPB("cloud", "region", "zone");
  ASSERT_RESULT(SendHeartbeat(common, registration));
  auto list_resp = ASSERT_RESULT(cluster_client_->ListLiveTabletServers());
  ASSERT_EQ(list_resp.servers_size(), 1);
  ASSERT_EQ(list_resp.servers(0).instance_id().permanent_uuid(), kUUID);

  ASSERT_OK(WaitFor(
      [this]() -> Result<bool> {
        auto resp = VERIFY_RESULT(cluster_client_->ListLiveTabletServers());
        return resp.servers_size() == 0;
      },
      MonoDelta::FromSeconds(30), "Tablet server never marked unresponsive"));

  // Heartbeat again to update the ts to live.
  ASSERT_RESULT(SendHeartbeat(common));
  ASSERT_EQ(list_resp.servers_size(), 1);
  ASSERT_EQ(list_resp.servers(0).instance_id().permanent_uuid(), kUUID);
  // Restart the master to verify marking the tserver as live was persisted.
  ASSERT_OK(mini_master_->Restart(true));
  list_resp = ASSERT_RESULT(cluster_client_->ListLiveTabletServers());
  ASSERT_EQ(list_resp.servers_size(), 1);
  ASSERT_EQ(list_resp.servers(0).instance_id().permanent_uuid(), kUUID);
}

// A placement that names a storage tier needs a live tserver that registered the tier for every
// replica, as replica selection can place them within the placement blocks, and the error names
// the tier only when the tier is the reason. A placement without a tier is unconstrained, so an
// all-hdd live placement still accepts it.
TEST_F(MasterTest, ValidateReplicationInfoRequiresTserversOnStorageTier) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_enable_tiered_storage) = true;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_catalog_manager_check_ts_count_for_create_table) = true;

  // Registers a live tserver in cloud1.region1.<zone> that has one storage tier. A placement uuid
  // puts it outside the live placement, where a read replica is.
  int next_port = 1000;
  auto register_ts = [&](const std::string& uuid, const std::string& zone,
                         const std::string& tier, const std::string& placement_uuid = "")
      -> Result<TSHeartbeatResponsePB> {
    TSRegistrationPB reg;
    *reg.mutable_common()->add_private_rpc_addresses() = MakeHostPortPB("localhost", next_port);
    *reg.mutable_common()->add_http_addresses() = MakeHostPortPB("localhost", next_port + 1000);
    ++next_port;
    auto* cloud_info = reg.mutable_common()->mutable_cloud_info();
    cloud_info->set_placement_cloud("cloud1");
    cloud_info->set_placement_region("region1");
    cloud_info->set_placement_zone(zone);
    if (!placement_uuid.empty()) {
      reg.mutable_common()->set_placement_uuid(placement_uuid);
    }
    reg.mutable_common()->add_storage_tiers(tier);
    TSToMasterCommonPB common;
    common.mutable_ts_instance()->set_permanent_uuid(uuid);
    common.mutable_ts_instance()->set_instance_seqno(1);
    return SendHeartbeat(common, reg);
  };

  auto placement = [](const std::string& storage_tier, int num_replicas) {
    PlacementInfoPB placement_info;
    placement_info.set_num_replicas(num_replicas);
    if (!storage_tier.empty()) {
      placement_info.set_storage_tier(storage_tier);
    }
    return placement_info;
  };
  // A block for cloud1.region1.<zone>, or for the whole region when zone is empty.
  auto add_block = [](PlacementInfoPB* placement_info, const std::string& zone,
                      int min_num_replicas) {
    auto* block = placement_info->add_placement_blocks();
    block->mutable_cloud_info()->set_placement_cloud("cloud1");
    block->mutable_cloud_info()->set_placement_region("region1");
    if (!zone.empty()) {
      block->mutable_cloud_info()->set_placement_zone(zone);
    }
    block->set_min_num_replicas(min_num_replicas);
  };
  auto validate = [this](const PlacementInfoPB& live_replicas)
      -> Result<ValidateReplicationInfoResponsePB> {
    ValidateReplicationInfoRequestPB req;
    *req.mutable_replication_info()->mutable_live_replicas() = live_replicas;
    ValidateReplicationInfoResponsePB resp;
    RETURN_NOT_OK(
        proxy_replication_->ValidateReplicationInfo(req, &resp, ResetAndGetController()));
    return resp;
  };

  // A read replica with the tier does not make it available to the live placement, and while
  // the live placement has no tserver at all the count message, not the tier one, is the right
  // one.
  ASSERT_RESULT(register_ts("ts-read-replica", "zone0", kDefaultStorageTier, "read-replica"));
  auto resp = ASSERT_RESULT(validate(placement(kDefaultStorageTier, 3)));
  ASSERT_TRUE(resp.has_error()) << resp.ShortDebugString();
  ASSERT_STR_CONTAINS(resp.error().status().message(), "whereas 0 are alive");

  for (int i = 0; i < 3; ++i) {
    ASSERT_RESULT(register_ts(Format("ts-$0", i), Format("zone$0", i), "hdd"));
  }

  // Three live hdd tservers: none is on ssd, so the tier is the reason.
  resp = ASSERT_RESULT(validate(placement(kDefaultStorageTier, 3)));
  ASSERT_TRUE(resp.has_error()) << resp.ShortDebugString();
  ASSERT_STR_CONTAINS(
      resp.error().status().message(),
      "No live tablet server has registered a data directory on storage tier ssd");

  resp = ASSERT_RESULT(validate(placement("hdd", 3)));
  ASSERT_FALSE(resp.has_error()) << resp.ShortDebugString();

  resp = ASSERT_RESULT(validate(placement("", 3)));
  ASSERT_FALSE(resp.has_error()) << resp.ShortDebugString();

  // A tier needs a qualified tserver for every replica, not only for a quorum: three tservers
  // accept an untiered 5-replica placement but not an hdd one.
  resp = ASSERT_RESULT(validate(placement("", 5)));
  ASSERT_FALSE(resp.has_error()) << resp.ShortDebugString();
  resp = ASSERT_RESULT(validate(placement("hdd", 5)));
  ASSERT_TRUE(resp.has_error()) << resp.ShortDebugString();
  ASSERT_STR_CONTAINS(
      resp.error().status().message(),
      "The placement needs 5 replicas on storage tier hdd, but only 3 can be placed on live "
      "tablet servers that have registered a data directory on it");

  // Within placement blocks the count follows replica selection: zone0 has one hdd tserver, so a
  // block that wants two replicas there leaves the placement one short although it has three hdd
  // tservers, while the untiered placement with the same blocks is accepted on a quorum.
  auto blocked = placement("hdd", 3);
  add_block(&blocked, "zone0", 2);
  add_block(&blocked, "zone1", 1);
  resp = ASSERT_RESULT(validate(blocked));
  ASSERT_TRUE(resp.has_error()) << resp.ShortDebugString();
  ASSERT_STR_CONTAINS(
      resp.error().status().message(),
      "The placement needs 3 replicas on storage tier hdd, but only 2 can be placed on live "
      "tablet servers that have registered a data directory on it");
  blocked.clear_storage_tier();
  resp = ASSERT_RESULT(validate(blocked));
  ASSERT_FALSE(resp.has_error()) << resp.ShortDebugString();

  // A tier tserver outside every block takes no replica: with blocks for zone0 and zone1 only,
  // the hdd tserver in zone2 does not count and the placement is one short. The ssd-only tserver
  // in zone0 counts for the untiered placement with the same blocks, not for the tiered one.
  ASSERT_RESULT(register_ts("ts-ssd", "zone0", kDefaultStorageTier));
  auto outside = placement("hdd", 3);
  add_block(&outside, "zone0", 1);
  add_block(&outside, "zone1", 1);
  resp = ASSERT_RESULT(validate(outside));
  ASSERT_TRUE(resp.has_error()) << resp.ShortDebugString();
  ASSERT_STR_CONTAINS(
      resp.error().status().message(),
      "The placement needs 3 replicas on storage tier hdd, but only 2 can be placed on live "
      "tablet servers that have registered a data directory on it");
  outside.clear_storage_tier();
  resp = ASSERT_RESULT(validate(outside));
  ASSERT_FALSE(resp.has_error()) << resp.ShortDebugString();

  // Blocks that overlap count a tserver once per block, while selection gives it to one block: a
  // region-wide block of three next to a zone0 block of one would count the zone0 hdd tserver
  // twice, so the count is capped at the three distinct hdd tservers and the 4-replica placement
  // is one short, while the untiered placement with the same blocks is accepted.
  auto overlapping = placement("hdd", 4);
  add_block(&overlapping, "zone0", 1);
  add_block(&overlapping, "", 3);
  resp = ASSERT_RESULT(validate(overlapping));
  ASSERT_TRUE(resp.has_error()) << resp.ShortDebugString();
  ASSERT_STR_CONTAINS(
      resp.error().status().message(),
      "The placement needs 4 replicas on storage tier hdd, but only 3 can be placed on live "
      "tablet servers that have registered a data directory on it");
  overlapping.clear_storage_tier();
  resp = ASSERT_RESULT(validate(overlapping));
  ASSERT_FALSE(resp.has_error()) << resp.ShortDebugString();

  // With tiered storage off the tier is not acted on, so the ssd placement is validated as
  // untiered and the all-hdd live placement accepts it.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_enable_tiered_storage) = false;
  resp = ASSERT_RESULT(validate(placement(kDefaultStorageTier, 3)));
  ASSERT_FALSE(resp.has_error()) << resp.ShortDebugString();
}

// The TSHeartbeat response has master_config only if the config_index in the request is lower than
// the committed_op_index of the master's committed Raft config.
TEST_F(MasterTest, HeartbeatMasterConfigOnlyWhenBehind) {
  const char* kTServerUuid = "my-ts-uuid";

  TSToMasterCommonPB common;
  common.mutable_ts_instance()->set_permanent_uuid(kTServerUuid);
  common.mutable_ts_instance()->set_instance_seqno(1);
  const auto universe_uuid =
      ASSERT_RESULT(mini_master_->catalog_manager().GetClusterConfig()).universe_uuid();

  // The lock-free index must agree with the locked config read it replaces.
  const auto committed_index =
      ASSERT_RESULT(mini_master_->catalog_manager_impl().GetCommittedConfigIndex());
  consensus::ConsensusStatePB cpb;
  ASSERT_OK(mini_master_->catalog_manager().GetCurrentConfig(&cpb));
  ASSERT_EQ(cpb.config().committed_op_index(), committed_index);

  auto heartbeat = [&](int64_t config_index) -> Result<TSHeartbeatResponsePB> {
    TSHeartbeatRequestPB req;
    TSHeartbeatResponsePB resp;
    req.mutable_common()->CopyFrom(common);
    req.set_universe_uuid(universe_uuid);
    req.set_config_index(config_index);
    RETURN_NOT_OK(proxy_heartbeat_->TSHeartbeat(req, &resp, ResetAndGetController()));
    return resp;
  };

  auto resp = ASSERT_RESULT(heartbeat(committed_index - 1));
  ASSERT_TRUE(resp.has_master_config());
  ASSERT_EQ(committed_index, resp.master_config().committed_op_index());

  resp = ASSERT_RESULT(heartbeat(committed_index));
  ASSERT_FALSE(resp.has_master_config());

  resp = ASSERT_RESULT(heartbeat(committed_index + 1));
  ASSERT_FALSE(resp.has_master_config());
}

TEST_F(MasterTest, TestListTablesWithoutMasterCrash) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_simulate_slow_table_create_secs) = 10;

  const char *kNamespaceName = "testnamespace";
  CreateNamespaceResponsePB resp;
  ASSERT_OK(CreateNamespace(kNamespaceName, YQLDatabase::YQL_DATABASE_CQL, &resp));

  auto task = [kNamespaceName, this]() {
    const char *kTableName = "testtable";
    const Schema kTableSchema({ ColumnSchema("key", DataType::INT32, ColumnKind::HASH) });
    shared_ptr<RpcController> controller;
    // Set an RPC timeout for the controllers.
    controller = make_shared<RpcController>();
    controller->set_timeout(MonoDelta::FromSeconds(FLAGS_TEST_simulate_slow_table_create_secs * 2));

    CreateTableRequestPB req;
    CreateTableResponsePB resp;

    req.set_name(kTableName);
    SchemaToPB(kTableSchema, req.mutable_schema());
    req.mutable_namespace_()->set_name(kNamespaceName);
    req.mutable_partition_schema()->set_hash_schema(PartitionSchemaPB::MULTI_COLUMN_HASH_SCHEMA);
    req.mutable_schema()->mutable_table_properties()->set_num_tablets(8);
    ASSERT_OK(this->proxy_ddl_->CreateTable(req, &resp, controller.get()));
    ASSERT_FALSE(resp.has_error());
    LOG(INFO) << "Done creating table";
  };

  std::thread t(task);

  // Delete the namespace (by NAME).
  {
    // Give the CreateTable request some time to start and find the namespace.
    SleepFor(MonoDelta::FromSeconds(FLAGS_TEST_simulate_slow_table_create_secs / 2));
    DeleteNamespaceRequestPB req;
    DeleteNamespaceResponsePB resp;
    req.mutable_namespace_()->set_name(kNamespaceName);
    ASSERT_OK(proxy_ddl_->DeleteNamespace(req, &resp, ResetAndGetController()));
    SCOPED_TRACE(resp.DebugString());
    ASSERT_FALSE(resp.has_error());
  }

  t.join();

  {
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_return_error_if_namespace_not_found) = true;
    ListTablesRequestPB req;
    ListTablesResponsePB resp;
    ASSERT_OK(proxy_ddl_->ListTables(req, &resp, ResetAndGetController()));
    LOG(INFO) << "Finished first ListTables request";
    ASSERT_TRUE(resp.has_error());
    string msg = resp.error().status().message();
    ASSERT_TRUE(msg.find("Keyspace identifier not found") != string::npos);

    // After turning off this flag, ListTables should skip the table with the error.
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_return_error_if_namespace_not_found) = false;
    ASSERT_OK(proxy_ddl_->ListTables(req, &resp, ResetAndGetController()));
    LOG(INFO) << "Finished second ListTables request";
    ASSERT_FALSE(resp.has_error());
  }
}

TEST_F(MasterTest, TestCatalog) {
  const char *kTableName = "testtb";
  const char *kOtherTableName = "tbtest";
  const Schema kTableSchema({
      ColumnSchema("key", DataType::INT32, ColumnKind::RANGE_ASC_NULL_FIRST),
      ColumnSchema("v1", DataType::UINT64),
      ColumnSchema("v2", DataType::STRING) });

  ASSERT_OK(CreateTable(kTableName, kTableSchema));

  ListTablesResponsePB tables;
  ASSERT_NO_FATALS(DoListAllTables(&tables));
  ASSERT_EQ(1 + kNumSystemTables, tables.tables_size());
  CheckTables(
      {
          std::make_tuple(kTableName, default_namespace_name, default_namespace_id,
              USER_TABLE_RELATION),
          EXPECTED_SYSTEM_TABLES
      }, tables);

  // Delete the table
  TableId id;
  ASSERT_OK(DeleteTableSync(default_namespace_name, kTableName, &id));

  // List tables, should show only system table
  ASSERT_NO_FATALS(DoListAllTables(&tables));
  ASSERT_EQ(kNumSystemTables, tables.tables_size());
  CheckTables(
      {
          EXPECTED_SYSTEM_TABLES
      }, tables);

  // Re-create the table
  ASSERT_OK(CreateTable(kTableName, kTableSchema));

  // Restart the master, verify the table still shows up.
  ASSERT_OK(mini_master_->Restart(true));

  ASSERT_NO_FATALS(DoListAllTables(&tables));
  ASSERT_EQ(1 + kNumSystemTables, tables.tables_size());
  CheckTables(
      {
          std::make_tuple(kTableName, default_namespace_name, default_namespace_id,
              USER_TABLE_RELATION),
          EXPECTED_SYSTEM_TABLES
      }, tables);

  // Test listing tables with a filter.
  ASSERT_OK(CreateTable(kOtherTableName, kTableSchema));

  {
    ListTablesRequestPB req;
    req.set_name_filter("test");
    DoListTables(req, &tables);
    ASSERT_EQ(2, tables.tables_size());
  }

  {
    ListTablesRequestPB req;
    req.set_name_filter("tb");
    DoListTables(req, &tables);
    ASSERT_EQ(2, tables.tables_size());
  }

  {
    ListTablesRequestPB req;
    req.set_name_filter(kTableName);
    DoListTables(req, &tables);
    ASSERT_EQ(1, tables.tables_size());
    ASSERT_EQ(kTableName, tables.tables(0).name());
  }

  {
    ListTablesRequestPB req;
    req.set_name_filter("btes");
    DoListTables(req, &tables);
    ASSERT_EQ(1, tables.tables_size());
    ASSERT_EQ(kOtherTableName, tables.tables(0).name());
  }

  {
    ListTablesRequestPB req;
    req.set_name_filter("randomname");
    DoListTables(req, &tables);
    ASSERT_EQ(0, tables.tables_size());
  }

  {
    ListTablesRequestPB req;
    req.set_name_filter("peer");
    DoListTables(req, &tables);
    ASSERT_EQ(1, tables.tables_size());
    ASSERT_EQ(kSystemPeersTableName, tables.tables(0).name());
  }

  {
    ListTablesRequestPB req;
    req.add_relation_type_filter(USER_TABLE_RELATION);
    DoListTables(req, &tables);
    ASSERT_EQ(2, tables.tables_size());
  }

  {
    ListTablesRequestPB req;
    req.add_relation_type_filter(INDEX_TABLE_RELATION);
    DoListTables(req, &tables);
    ASSERT_EQ(0, tables.tables_size());
  }

  {
    ListTablesRequestPB req;
    req.add_relation_type_filter(MATVIEW_TABLE_RELATION);
    DoListTables(req, &tables);
    ASSERT_EQ(0, tables.tables_size());
  }

  {
    ListTablesRequestPB req;
    req.add_relation_type_filter(COLOCATED_PARENT_TABLE_RELATION);
    DoListTables(req, &tables);
    ASSERT_EQ(0, tables.tables_size());
  }

  {
    ListTablesRequestPB req;
    req.add_relation_type_filter(SYSTEM_TABLE_RELATION);
    DoListTables(req, &tables);
    ASSERT_EQ(kNumSystemTables, tables.tables_size());
  }

  {
    ListTablesRequestPB req;
    req.add_relation_type_filter(SYSTEM_TABLE_RELATION);
    req.add_relation_type_filter(USER_TABLE_RELATION);
    DoListTables(req, &tables);
    ASSERT_EQ(kNumSystemTables + 2, tables.tables_size());
  }
}

TEST_F(MasterTest, TestListTablesIncludesIndexedTableId) {
  // Create a new PGSQL namespace.
  NamespaceName test_name = "test_pgsql";
  CreateNamespaceResponsePB resp;
  NamespaceId nsid;
  ASSERT_OK(CreateNamespace(test_name, YQLDatabase::YQL_DATABASE_PGSQL, &resp));
  nsid = resp.id();

  const Schema kTableSchema({
      ColumnSchema("key", DataType::INT32, ColumnKind::RANGE_ASC_NULL_FIRST),
      ColumnSchema("v1", DataType::UINT64),
      ColumnSchema("v2", DataType::STRING) });
  const TableName kTableNamePgsql = "testtb_pgsql";
  ASSERT_OK(CreatePgsqlTable(nsid, kTableNamePgsql, kTableSchema));

  ListTablesResponsePB tables;
  TableId id;
  {
    ListTablesRequestPB req;
    req.set_name_filter("testtb_pgsql");
    DoListTables(req, &tables);
    ASSERT_EQ(1, tables.tables_size());
    id = tables.tables(0).id();
  }

  master::CreateTableRequestPB req;
  IndexInfoPB index_info;
  index_info.set_indexed_table_id(id);
  index_info.set_hash_column_count(1);
  index_info.add_indexed_hash_column_ids(10);
  auto *col = index_info.add_columns();
  col->set_column_name("v1");
  col->set_indexed_column_id(10);
  req.mutable_index_info()->CopyFrom(index_info);
  req.set_indexed_table_id(id);
  const TableName kIndexNamePgsql = "testin_pgsql";
  const Schema kIndexSchema(
      {ColumnSchema("v1", DataType::UINT64, ColumnKind::RANGE_ASC_NULL_FIRST)});
  ASSERT_OK(CreatePgsqlTable(nsid, kIndexNamePgsql, kIndexSchema, &req));
  {
    ListTablesRequestPB req;
    req.set_name_filter("testin_pgsql");
    DoListTables(req, &tables);
    ASSERT_EQ(1, tables.tables_size());
    ASSERT_TRUE(tables.tables(0).has_indexed_table_id());
    ASSERT_EQ(id, tables.tables(0).indexed_table_id());
  }
}

TEST_F(MasterTest, TestParentBasedTableToTabletMappingFlag) {
  // This test is for the new parent table based mapping from tables to tablets. It verifies we only
  // use the new schema for user tables when the flag is set. In particular this test verifies:
  //   1. We never use the new parent table based schema for system tables.
  //   2. When the flag is set, we use the new parent table based schema for user tables.
  //   3. When the flag is not set we use the old mapping schema for user tables.
  const std::string kNewSchemaTableName = "newschema";
  const std::string kOldSchemaTableName = "oldschema";
  const Schema kTableSchema(
      {ColumnSchema("key", DataType::INT32, ColumnKind::RANGE_ASC_NULL_FIRST),
       ColumnSchema("v1", DataType::UINT64),
       ColumnSchema("v2", DataType::STRING)});
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_use_parent_table_id_field) = true;
  ASSERT_OK(CreateTable(kNewSchemaTableName, kTableSchema));
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_use_parent_table_id_field) = false;
  ASSERT_OK(CreateTable(kOldSchemaTableName, kTableSchema));

  auto tables = mini_master_->catalog_manager_impl().GetTables(GetTablesMode::kAll);
  for (const auto& table : tables) {
    for (const auto& tablet : ASSERT_RESULT(table->GetTabletsIncludeInactive())) {
      if (table->is_system() &&
          tablet->LockForRead().data().pb.hosted_tables_mapped_by_parent_id()) {
        FAIL() << Format(
            "System table $0 has tablet $1 using the new schema", table->name(), tablet->id());
      }
    }
  }

  auto find_table = [&tables](const std::string& name) -> Result<TableInfoPtr> {
    auto table_it = std::find_if(
        tables.begin(), tables.end(),
        [&name](const TableInfoPtr& table_info) { return table_info->name() == name; });
    if (table_it != tables.end()) {
      return *table_it;
    } else {
      return STATUS_FORMAT(NotFound, "Couldn't find table $0", name);
    }
  };

  auto tablet_uses_new_schema = [](const TabletInfoPtr& tablet_info) {
    return tablet_info->LockForRead().data().pb.hosted_tables_mapped_by_parent_id();
  };

  const auto new_schema_tablets = ASSERT_RESULT(
      ASSERT_RESULT(find_table(kNewSchemaTableName))->GetTabletsIncludeInactive());
  EXPECT_TRUE(
      std::all_of(new_schema_tablets.begin(), new_schema_tablets.end(), tablet_uses_new_schema));
  EXPECT_GT(new_schema_tablets.size(), 0);

  auto old_schema_tablets = ASSERT_RESULT(
      ASSERT_RESULT(find_table(kOldSchemaTableName))->GetTabletsIncludeInactive());
  EXPECT_TRUE(
      std::none_of(old_schema_tablets.begin(), old_schema_tablets.end(), tablet_uses_new_schema));
  EXPECT_GT(old_schema_tablets.size(), 0);
}

TEST_F(MasterTest, TestCatalogHasBlockCache) {
  // Restart mini_master
  ASSERT_OK(mini_master_->Restart(true));

  // Check prometheus metrics via webserver to verify block_cache metrics exist
  string addr = AsString(mini_master_->bound_http_addr());
  string url = Format("http://$0/prometheus-metrics", AsString(addr));
  EasyCurl curl;
  faststring buf;

  ASSERT_OK(curl.FetchURL(url, &buf));
  ASSERT_STR_CONTAINS(buf.ToString(), "block_cache_usage");

  // Check block cache usage metric directly and verify usage is greater than 0.
  const auto metric_map = mini_master_->master()->metric_entity()->TEST_UsageMetricsMap();

  auto cache_usage = down_cast<AtomicGauge<uint64_t>*>(
      FindOrDie(metric_map, &METRIC_block_cache_usage).get());

  ASSERT_GT(cache_usage->value(), 0);
}

TEST_F(MasterTest, TestTablegroups) {
  TablegroupId kTablegroupId = GetPgsqlTablegroupId(12345, 67890);
  TableId      kTableId = GetPgsqlTableId(123455, 67891);
  const char*  kTableName = "test_table";
  const Schema kTableSchema({
      ColumnSchema("key", DataType::INT32, ColumnKind::RANGE_ASC_NULL_FIRST) });
  const NamespaceName ns_name = "test_tablegroup_ns";

  // Create a new namespace.
  NamespaceId ns_id;
  {
    CreateNamespaceResponsePB resp;
    ASSERT_OK(CreateNamespace(ns_name, YQL_DATABASE_PGSQL, &resp));
    ns_id = resp.id();
  }

  {
    ListNamespacesResponsePB namespaces;
    ASSERT_NO_FATALS(DoListAllNamespaces(YQL_DATABASE_PGSQL, &namespaces));
    ASSERT_EQ(1, namespaces.namespaces_size());
    CheckNamespaces(
        {
            std::make_tuple(ns_name, ns_id)
        }, namespaces);
  }

  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_tablegroup_master_only) = true;
  // Create tablegroup and ensure it exists in catalog manager maps.
  ASSERT_OK(CreateTablegroup(kTablegroupId, ns_id, ns_name, "" /* tablespace_id */));
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_tablegroup_master_only) = false;

  ListTablegroupsRequestPB req;
  req.set_namespace_id(ns_id);
  {
    ListTablegroupsResponsePB resp;
    ASSERT_NO_FATALS(DoListTablegroups(req, &resp));

    bool tablegroup_found = false;
    for (auto& tg : *resp.mutable_tablegroups()) {
      if (tg.id().compare(kTablegroupId) == 0) {
        tablegroup_found = true;
      }
    }
    ASSERT_TRUE(tablegroup_found);
  }

  // Restart the master, verify the tablegroup still shows up
  ASSERT_OK(mini_master_->Restart(true));
  {
    ListTablegroupsResponsePB resp;
    ASSERT_NO_FATALS(DoListTablegroups(req, &resp));

    bool tablegroup_found = false;
    for (auto& tg : *resp.mutable_tablegroups()) {
      if (tg.id().compare(kTablegroupId) == 0) {
        tablegroup_found = true;
      }
    }
    ASSERT_TRUE(tablegroup_found);
  }

  // Now ensure that a table can be created in the tablegroup.
  ASSERT_OK(CreateTablegroupTable(ns_id, kTableId, kTableName, kTablegroupId, kTableSchema));

  // Delete the table to clean up tablegroup.
  ASSERT_OK(DeleteTableById(kTableId));

  // Delete the tablegroup.
  ASSERT_OK(DeleteTablegroup(kTablegroupId));
}

// Regression test for KUDU-253/KUDU-592: crash if the schema passed to CreateTable
// is invalid.
TEST_F(MasterTest, TestCreateTableInvalidSchema) {
  CreateTableRequestPB req;
  CreateTableResponsePB resp;

  req.set_name("table");
  req.mutable_namespace_()->set_name(default_namespace_name);
  for (int i = 0; i < 2; i++) {
    ColumnSchemaPB* col = req.mutable_schema()->add_columns();
    col->set_name("col");
    QLType::Create(DataType::INT32)->ToQLTypePB(col->mutable_type());
    col->set_is_key(true);
  }

  ASSERT_OK(proxy_ddl_->CreateTable(req, &resp, ResetAndGetController()));
  SCOPED_TRACE(resp.DebugString());
  ASSERT_TRUE(resp.has_error());
  ASSERT_EQ(AppStatusPB::INVALID_ARGUMENT, resp.error().status().code());
  ASSERT_EQ("Duplicate column name: col", resp.error().status().message());
}

// Regression test for KUDU-253/KUDU-592: crash if the GetTableLocations RPC call is
// invalid.
TEST_F(MasterTest, TestInvalidGetTableLocations) {
  const TableName kTableName = "test";
  Schema schema({ ColumnSchema("key", DataType::INT32, ColumnKind::RANGE_ASC_NULL_FIRST) });
  ASSERT_OK(CreateTable(kTableName, schema));
  {
    GetTableLocationsRequestPB req;
    GetTableLocationsResponsePB resp;
    req.mutable_table()->set_table_name(kTableName);
    // Set the "start" key greater than the "end" key.
    req.set_partition_key_start("zzzz");
    req.set_partition_key_end("aaaa");
    ASSERT_OK(proxy_client_->GetTableLocations(req, &resp, ResetAndGetController()));
    SCOPED_TRACE(resp.DebugString());
    ASSERT_TRUE(resp.has_error());
    ASSERT_EQ(AppStatusPB::INVALID_ARGUMENT, resp.error().status().code());
    ASSERT_EQ("start partition key is greater than the end partition key",
              resp.error().status().message());
  }
}

// Test for DB-6087. Previously, GetTabletLocations was not looking at the tablespace overrides for
// number of replicas. This test follows some change in logic to make sure we are using checking
// the tablespace first before defaulting to cluster config.
TEST_F(MasterTest, GetNumTabletReplicasChecksTablespace) {
  const TableName kTableName = "test";
  Schema schema({ ColumnSchema("key", DataType::INT32, ColumnKind::RANGE_ASC_NULL_FIRST) });
  auto cluster_config = ASSERT_RESULT(cluster_client_->GetMasterClusterConfig());
  auto replication_info = cluster_config.mutable_replication_info();

  // update replication info
  int kNumClusterLiveReplicas = 5;
  auto* live_replicas = replication_info->mutable_live_replicas();
  live_replicas->set_num_replicas(kNumClusterLiveReplicas);
  ASSERT_OK(UpdateMasterClusterConfig(&cluster_config));

  // set tablespace replication info to be different than cluster config
  int kNumTableLiveReplicas = 2;
  CreateTableRequestPB req;
  live_replicas = req.mutable_replication_info()->mutable_live_replicas();
  live_replicas->set_num_replicas(kNumTableLiveReplicas);
  ASSERT_OK(DoCreateTable(kTableName, schema, &req));

  TableId table_id;
  {
    ListTablesResponsePB tables;
    ASSERT_NO_FATALS(DoListAllTables(&tables));
    ASSERT_EQ(1 + kNumSystemTables, tables.tables_size());
    for (auto& t : *tables.mutable_tables()) {
      if (t.name().compare(kTableName) == 0) {
        table_id = t.id();
      }
    }
  }

  ASSERT_OK(mini_master_->master()->WaitUntilCatalogManagerIsLeaderAndReadyForTests());
  auto table = mini_master_->catalog_manager_impl().GetTableInfo(table_id);
  int num_live_replicas = 0, num_read_replicas = 0;
  ASSERT_OK(mini_master_->catalog_manager_impl().GetExpectedNumberOfReplicasForTable(
      table, &num_live_replicas, &num_read_replicas));
  ASSERT_EQ(num_live_replicas + num_read_replicas, kNumTableLiveReplicas);

  for (auto& tablet : ASSERT_RESULT(table->GetTablets())) {
    num_live_replicas = 0, num_read_replicas = 0;
    ASSERT_OK(mini_master_->catalog_manager_impl().GetExpectedNumberOfReplicasForTablet(
        tablet->id(), &num_live_replicas, &num_read_replicas));
    ASSERT_EQ(num_live_replicas + num_read_replicas, kNumTableLiveReplicas);
  }
}

// Test for DB-6087. This case ensures the tablespace RF defaults to cluster RF when there are no
// table level overrides.
TEST_F(MasterTest, GetNumTabletReplicasDefaultsToClusterConfig) {
  const TableName kTableName = "test";
  Schema schema({ ColumnSchema("key", DataType::INT32, ColumnKind::RANGE_ASC_NULL_FIRST) });
  auto cluster_config = ASSERT_RESULT(cluster_client_->GetMasterClusterConfig());
  auto replication_info = cluster_config.mutable_replication_info();

  // update replication info
  int kNumClusterLiveReplicas = 5;
  auto* live_replicas = replication_info->mutable_live_replicas();
  live_replicas->set_num_replicas(kNumClusterLiveReplicas);
  ASSERT_OK(UpdateMasterClusterConfig(&cluster_config));

  CreateTableRequestPB req;
  ASSERT_OK(DoCreateTable(kTableName, schema, &req));

  TableId table_id;
  {
    ListTablesResponsePB tables;
    ASSERT_NO_FATALS(DoListAllTables(&tables));
    ASSERT_EQ(1 + kNumSystemTables, tables.tables_size());
    for (auto& t : *tables.mutable_tables()) {
      if (t.name().compare(kTableName) == 0) {
        table_id = t.id();
      }
    }
  }

  ASSERT_OK(mini_master_->master()->WaitUntilCatalogManagerIsLeaderAndReadyForTests());
  auto table = mini_master_->catalog_manager_impl().GetTableInfo(table_id);
  int num_live_replicas = 0, num_read_replicas = 0;
  ASSERT_OK(mini_master_->catalog_manager_impl().GetExpectedNumberOfReplicasForTable(
      table, &num_live_replicas, &num_read_replicas));
  ASSERT_EQ(num_live_replicas + num_read_replicas, kNumClusterLiveReplicas);

  for (auto& tablet : ASSERT_RESULT(table->GetTablets())) {
    num_live_replicas = 0, num_read_replicas = 0;
    ASSERT_OK(mini_master_->catalog_manager_impl().GetExpectedNumberOfReplicasForTablet(
        tablet->id(), &num_live_replicas, &num_read_replicas));
    ASSERT_EQ(num_live_replicas + num_read_replicas, kNumClusterLiveReplicas);
  }
}

TEST_F(MasterTest, TestInvalidPlacementInfo) {
  const TableName kTableName = "test";
  Schema schema({ColumnSchema("key", DataType::INT32, ColumnKind::RANGE_ASC_NULL_FIRST)});
  auto cluster_config = ASSERT_RESULT(cluster_client_->GetMasterClusterConfig());
  CreateTableRequestPB req;

  // Fail due to not cloud_info.
  auto* live_replicas = cluster_config.mutable_replication_info()->mutable_live_replicas();
  live_replicas->set_num_replicas(5);
  auto* pb = live_replicas->add_placement_blocks();
  ASSERT_OK(UpdateMasterClusterConfig(&cluster_config));
  Status s = DoCreateTable(kTableName, schema, &req);
  ASSERT_TRUE(s.IsInvalidArgument());

  auto* cloud_info = pb->mutable_cloud_info();
  pb->set_min_num_replicas(live_replicas->num_replicas() + 1);
  LOG(INFO) << __func__
            << ": expect update cluster config failed due to min_num_replicas being more than "
               "num_replicas.";
  s = UpdateMasterClusterConfig(&cluster_config);
  ASSERT_TRUE(s.IsIllegalState()) << s;

  // Fail because there are no TServers matching the given placement policy.
  pb->set_min_num_replicas(live_replicas->num_replicas());
  cloud_info->set_placement_cloud("fail");
  ASSERT_OK(UpdateMasterClusterConfig(&cluster_config));
  s = DoCreateTable(kTableName, schema, &req);
  LOG(INFO) << __func__
            << ": expect create table failed because there are no tservers matching the given "
               "placement policy";
  ASSERT_TRUE(s.IsInvalidArgument());
}

TEST_F(MasterTest, TestNamespaces) {
  ListNamespacesResponsePB namespaces;

  // Check default namespace.
  {
    ASSERT_NO_FATALS(DoListAllNamespaces(&namespaces));
    // Including system namespace.
    ASSERT_EQ(1 + kNumSystemNamespaces, namespaces.namespaces_size());
    CheckNamespaces(
        {
            EXPECTED_DEFAULT_AND_SYSTEM_NAMESPACES
        }, namespaces);
  }

  // Create a new namespace.
  const NamespaceName other_ns_name = "testns";
  NamespaceId other_ns_id;
  {
    CreateNamespaceResponsePB resp;
    ASSERT_OK(CreateNamespace(other_ns_name, &resp));
    other_ns_id = resp.id();
  }
  {
    ASSERT_NO_FATALS(DoListAllNamespaces(&namespaces));
    // Including system namespace.
    ASSERT_EQ(2 + kNumSystemNamespaces, namespaces.namespaces_size());
    CheckNamespaces(
        {
            EXPECTED_DEFAULT_AND_SYSTEM_NAMESPACES,
            std::make_tuple(other_ns_name, other_ns_id),
        }, namespaces);
  }

  // Try to create the existing namespace twice.
  {
    CreateNamespaceResponsePB resp;
    const Status s = CreateNamespace(other_ns_name, &resp);
    ASSERT_TRUE(s.IsAlreadyPresent()) << s.ToString();
    ASSERT_STR_CONTAINS(s.ToString(),
        Format("Keyspace '$0' already exists", other_ns_name));
  }
  {
    ASSERT_NO_FATALS(DoListAllNamespaces(&namespaces));
    // Including system namespace.
    ASSERT_EQ(2 + kNumSystemNamespaces, namespaces.namespaces_size());
    CheckNamespaces(
        {
            EXPECTED_DEFAULT_AND_SYSTEM_NAMESPACES,
            std::make_tuple(other_ns_name, other_ns_id),
        }, namespaces);
  }

  // Delete the namespace (by ID).
  {
    DeleteNamespaceRequestPB req;
    DeleteNamespaceResponsePB resp;
    req.mutable_namespace_()->set_id(other_ns_id);
    ASSERT_OK(proxy_ddl_->DeleteNamespace(req, &resp, ResetAndGetController()));
    SCOPED_TRACE(resp.DebugString());
    ASSERT_FALSE(resp.has_error());
  }
  {
    ASSERT_NO_FATALS(DoListAllNamespaces(&namespaces));
    // Including system namespace.
    ASSERT_EQ(1 + kNumSystemNamespaces, namespaces.namespaces_size());
    CheckNamespaces(
        {
            EXPECTED_DEFAULT_AND_SYSTEM_NAMESPACES
        }, namespaces);
  }

  // Re-create the namespace once again.
  {
    CreateNamespaceResponsePB resp;
    ASSERT_OK(CreateNamespace(other_ns_name, &resp));
    other_ns_id = resp.id();
  }
  {
    ASSERT_NO_FATALS(DoListAllNamespaces(&namespaces));
    // Including system namespace.
    ASSERT_EQ(2 + kNumSystemNamespaces, namespaces.namespaces_size());
    CheckNamespaces(
        {
            EXPECTED_DEFAULT_AND_SYSTEM_NAMESPACES,
            std::make_tuple(other_ns_name, other_ns_id),
        }, namespaces);
  }

  // Delete the namespace (by NAME).
  {
    DeleteNamespaceRequestPB req;
    DeleteNamespaceResponsePB resp;
    req.mutable_namespace_()->set_name(other_ns_name);
    ASSERT_OK(proxy_ddl_->DeleteNamespace(req, &resp, ResetAndGetController()));
    SCOPED_TRACE(resp.DebugString());
    ASSERT_FALSE(resp.has_error());
  }
  {
    ASSERT_NO_FATALS(DoListAllNamespaces(&namespaces));
    // Including system namespace.
    ASSERT_EQ(1 + kNumSystemNamespaces, namespaces.namespaces_size());
    CheckNamespaces(
        {
            EXPECTED_DEFAULT_AND_SYSTEM_NAMESPACES
        }, namespaces);
  }

  // Try to create the 'default' namespace.
  {
    CreateNamespaceResponsePB resp;
    const Status s = CreateNamespace(default_namespace_name, &resp);
    ASSERT_TRUE(s.IsAlreadyPresent()) << s.ToString();
    ASSERT_STR_CONTAINS(s.ToString(),
        Format("Keyspace '$0' already exists", default_namespace_name));
  }
  {
    ASSERT_NO_FATALS(DoListAllNamespaces(&namespaces));
    // Including system namespace.
    ASSERT_EQ(1 + kNumSystemNamespaces, namespaces.namespaces_size());
    CheckNamespaces(
        {
            EXPECTED_DEFAULT_AND_SYSTEM_NAMESPACES
        }, namespaces);
  }

  // Try to delete a non-existing namespace - by NAME.
  {
    DeleteNamespaceRequestPB req;
    DeleteNamespaceResponsePB resp;

    req.mutable_namespace_()->set_name("nonexistingns");
    ASSERT_OK(proxy_ddl_->DeleteNamespace(req, &resp, ResetAndGetController()));
    SCOPED_TRACE(resp.DebugString());
    ASSERT_TRUE(resp.has_error());
    ASSERT_EQ(resp.error().code(), MasterErrorPB::NAMESPACE_NOT_FOUND);
    ASSERT_EQ(resp.error().status().code(), AppStatusPB::NOT_FOUND);
    ASSERT_STR_CONTAINS(resp.error().status().ShortDebugString(), "YCQL keyspace name not found");
  }
  {
    ASSERT_NO_FATALS(DoListAllNamespaces(&namespaces));
    // Including system namespace.
    ASSERT_EQ(1 + kNumSystemNamespaces, namespaces.namespaces_size());
    CheckNamespaces(
        {
            EXPECTED_DEFAULT_AND_SYSTEM_NAMESPACES
        }, namespaces);
  }
}

TEST_F(MasterTest, TestNamespaceSeparation) {
  ListNamespacesResponsePB namespaces;

  // Check default namespace.
  {
    ASSERT_NO_FATALS(DoListAllNamespaces(&namespaces));
    // Including system namespace.
    ASSERT_EQ(1 + kNumSystemNamespaces, namespaces.namespaces_size());
    CheckNamespaces(
        {
            EXPECTED_DEFAULT_AND_SYSTEM_NAMESPACES
        }, namespaces);
  }

  // Create a new namespace for each of YCQL, YSQL and YEDIS database types.
  CreateNamespaceResponsePB resp;
  ASSERT_OK(CreateNamespace("test_cql", YQLDatabase::YQL_DATABASE_CQL, &resp));
  const NamespaceId cql_ns_id = resp.id();
  ASSERT_OK(CreateNamespace("test_pgsql", YQLDatabase::YQL_DATABASE_PGSQL, &resp));
  const NamespaceId pgsql_ns_id = resp.id();
  ASSERT_OK(CreateNamespace("test_redis", YQLDatabase::YQL_DATABASE_REDIS, &resp));
  const NamespaceId redis_ns_id = resp.id();

  // List all namespaces and by each database type.
  ASSERT_NO_FATALS(DoListAllNamespaces(&namespaces));
  ASSERT_EQ(4 + kNumSystemNamespaces, namespaces.namespaces_size());
  CheckNamespaces(
      {
        EXPECTED_DEFAULT_AND_SYSTEM_NAMESPACES,
        std::make_tuple("test_cql", cql_ns_id),
        std::make_tuple("test_pgsql", pgsql_ns_id),
        std::make_tuple("test_redis", redis_ns_id),
      }, namespaces);

  ASSERT_NO_FATALS(DoListAllNamespaces(YQLDatabase::YQL_DATABASE_CQL, &namespaces));
  ASSERT_EQ(2 + kNumSystemNamespaces, namespaces.namespaces_size());
  CheckNamespaces(
      {
        // Defalt and system namespaces are created in YCQL.
        EXPECTED_DEFAULT_AND_SYSTEM_NAMESPACES,
        std::make_tuple("test_cql", cql_ns_id),
      }, namespaces);

  ASSERT_NO_FATALS(DoListAllNamespaces(YQLDatabase::YQL_DATABASE_PGSQL, &namespaces));
  ASSERT_EQ(1, namespaces.namespaces_size());
  CheckNamespaces(
      {
        std::make_tuple("test_pgsql", pgsql_ns_id),
      }, namespaces);

  ASSERT_NO_FATALS(DoListAllNamespaces(YQLDatabase::YQL_DATABASE_REDIS, &namespaces));
  ASSERT_EQ(1, namespaces.namespaces_size());
  CheckNamespaces(
      {
        std::make_tuple("test_redis", redis_ns_id),
      }, namespaces);
}

TEST_F(MasterTest, TestDeletingNonEmptyNamespace) {
  ListNamespacesResponsePB namespaces;

  // Create a new namespace.
  const NamespaceName other_ns_name = "testns";
  NamespaceId other_ns_id;
  const NamespaceName other_ns_pgsql_name = "testns_pgsql";
  NamespaceId other_ns_pgsql_id;
  {
    CreateNamespaceResponsePB resp;
    ASSERT_OK(CreateNamespace(other_ns_name, &resp));
    other_ns_id = resp.id();
  }
  {
    CreateNamespaceResponsePB resp;
    ASSERT_OK(CreateNamespace(other_ns_pgsql_name, YQLDatabase::YQL_DATABASE_PGSQL, &resp));
    other_ns_pgsql_id = resp.id();
  }
  {
    ASSERT_NO_FATALS(DoListAllNamespaces(&namespaces));
    ASSERT_EQ(3 + kNumSystemNamespaces, namespaces.namespaces_size());
    CheckNamespaces(
        {
            EXPECTED_DEFAULT_AND_SYSTEM_NAMESPACES,
            std::make_tuple(other_ns_name, other_ns_id),
            std::make_tuple(other_ns_pgsql_name, other_ns_pgsql_id)
        }, namespaces);
  }
  {
    ASSERT_NO_FATALS(DoListAllNamespaces(YQLDatabase::YQL_DATABASE_PGSQL, &namespaces));
    ASSERT_EQ(1, namespaces.namespaces_size());
    CheckNamespaces(
        {
            std::make_tuple(other_ns_pgsql_name, other_ns_pgsql_id)
        }, namespaces);
  }

  // Create a table.
  const TableName kTableName = "testtb";
  const TableName kTableNamePgsql = "testtb_pgsql";
  const Schema kTableSchema({
      ColumnSchema("key", DataType::INT32, ColumnKind::RANGE_ASC_NULL_FIRST) });

  ASSERT_OK(CreateTable(other_ns_name, kTableName, kTableSchema));
  ASSERT_OK(CreatePgsqlTable(other_ns_pgsql_id, kTableNamePgsql + "_1", kTableSchema));
  ASSERT_OK(CreatePgsqlTable(other_ns_pgsql_id, kTableNamePgsql + "_2", kTableSchema));

  {
    ListTablesResponsePB tables;
    ASSERT_NO_FATALS(DoListAllTables(&tables));
    ASSERT_EQ(3 + kNumSystemTables, tables.tables_size());
    CheckTables(
        {
            std::make_tuple(kTableName, other_ns_name, other_ns_id, USER_TABLE_RELATION),
            std::make_tuple(kTableNamePgsql + "_1", other_ns_pgsql_name, other_ns_pgsql_id,
                USER_TABLE_RELATION),
            std::make_tuple(kTableNamePgsql + "_2", other_ns_pgsql_name, other_ns_pgsql_id,
                USER_TABLE_RELATION),
            EXPECTED_SYSTEM_TABLES
        }, tables);
  }

  // You should be able to successfully delete a non-empty PGSQL Database - by ID only
  {
    DeleteNamespaceRequestPB req;
    DeleteNamespaceResponsePB resp;
    req.set_database_type(YQLDatabase::YQL_DATABASE_PGSQL);
    req.mutable_namespace_()->set_id(other_ns_pgsql_id);
    ASSERT_OK(proxy_ddl_->DeleteNamespace(req, &resp, ResetAndGetController()));
    SCOPED_TRACE(resp.DebugString());
    ASSERT_FALSE(resp.has_error());

    // Must wait for IsDeleteNamespaceDone with PGSQL Namespaces.
    IsDeleteNamespaceDoneRequestPB del_req;
    del_req.mutable_namespace_()->set_id(other_ns_pgsql_id);
    del_req.mutable_namespace_()->set_database_type(YQLDatabase::YQL_DATABASE_PGSQL);
    ASSERT_OK(DeleteNamespaceWait(del_req));
  }
  {
    ASSERT_NO_FATALS(DoListAllNamespaces(&namespaces));
    ASSERT_EQ(2 + kNumSystemNamespaces, namespaces.namespaces_size());
    CheckNamespaces(
        {
            EXPECTED_DEFAULT_AND_SYSTEM_NAMESPACES,
            std::make_tuple(other_ns_name, other_ns_id)
        }, namespaces);
  }
  {
    // verify that the table for that database also went away
    ListTablesResponsePB tables;
    ASSERT_NO_FATALS(DoListAllTables(&tables));
    ASSERT_EQ(1 + kNumSystemTables, tables.tables_size());
    CheckTables(
        {
            std::make_tuple(kTableName, other_ns_name, other_ns_id, USER_TABLE_RELATION),
            EXPECTED_SYSTEM_TABLES
        }, tables);
  }

  // Try to delete the non-empty namespace - by NAME.
  {
    DeleteNamespaceRequestPB req;
    DeleteNamespaceResponsePB resp;

    req.mutable_namespace_()->set_name(other_ns_name);
    ASSERT_OK(proxy_ddl_->DeleteNamespace(req, &resp, ResetAndGetController()));
    SCOPED_TRACE(resp.DebugString());
    ASSERT_TRUE(resp.has_error());
    ASSERT_EQ(resp.error().code(), MasterErrorPB::NAMESPACE_IS_NOT_EMPTY);
    ASSERT_EQ(resp.error().status().code(), AppStatusPB::INVALID_ARGUMENT);
    ASSERT_STR_CONTAINS(resp.error().status().ShortDebugString(),
        "Cannot delete keyspace which has table: " + kTableName);
  }
  {
    ASSERT_NO_FATALS(DoListAllNamespaces(&namespaces));
    ASSERT_EQ(2 + kNumSystemNamespaces, namespaces.namespaces_size());
    CheckNamespaces(
        {
            EXPECTED_DEFAULT_AND_SYSTEM_NAMESPACES,
            std::make_tuple(other_ns_name, other_ns_id),
        }, namespaces);
  }

  // Try to delete the non-empty namespace - by ID.
  {
    DeleteNamespaceRequestPB req;
    DeleteNamespaceResponsePB resp;

    req.mutable_namespace_()->set_id(other_ns_id);
    ASSERT_OK(proxy_ddl_->DeleteNamespace(req, &resp, ResetAndGetController()));
    SCOPED_TRACE(resp.DebugString());
    ASSERT_TRUE(resp.has_error());
    ASSERT_EQ(resp.error().code(), MasterErrorPB::NAMESPACE_IS_NOT_EMPTY);
    ASSERT_EQ(resp.error().status().code(), AppStatusPB::INVALID_ARGUMENT);
    ASSERT_STR_CONTAINS(resp.error().status().ShortDebugString(),
        "Cannot delete keyspace which has table: " + kTableName);
  }
  {
    ASSERT_NO_FATALS(DoListAllNamespaces(&namespaces));
    ASSERT_EQ(2 + kNumSystemNamespaces, namespaces.namespaces_size());
    CheckNamespaces(
        {
            EXPECTED_DEFAULT_AND_SYSTEM_NAMESPACES,
            std::make_tuple(other_ns_name, other_ns_id),
        }, namespaces);
  }

  // Delete the table.
  ASSERT_OK(DeleteTable(other_ns_name, kTableName));

  // List tables, should show only system table.
  {
    ListTablesResponsePB tables;
    ASSERT_NO_FATALS(DoListAllTables(&tables));
    ASSERT_EQ(kNumSystemTables, tables.tables_size());
    CheckTables(
        {
            EXPECTED_SYSTEM_TABLES
        }, tables);
  }

  // Delete the namespace (by NAME).
  {
    DeleteNamespaceRequestPB req;
    DeleteNamespaceResponsePB resp;
    req.mutable_namespace_()->set_name(other_ns_name);
    ASSERT_OK(proxy_ddl_->DeleteNamespace(req, &resp, ResetAndGetController()));
    SCOPED_TRACE(resp.DebugString());
    ASSERT_FALSE(resp.has_error());
  }
  {
    ASSERT_NO_FATALS(DoListAllNamespaces(&namespaces));
    ASSERT_EQ(1 + kNumSystemNamespaces, namespaces.namespaces_size());
    CheckNamespaces(
        {
            EXPECTED_DEFAULT_AND_SYSTEM_NAMESPACES
        }, namespaces);
  }
}

// Dropping a YSQL database deletes its base tables, indexes and colocation parents together in
// CatalogManager::DeleteYsqlDBTables. The other namespace deletion tests only create base tables.
TEST_F(MasterTest, TestDeletingNamespaceWithIndexesAndTablegroup) {
  const NamespaceName ns_name = "test_pgsql";
  CreateNamespaceResponsePB ns_resp;
  ASSERT_OK(CreateNamespace(ns_name, YQLDatabase::YQL_DATABASE_PGSQL, &ns_resp));
  const NamespaceId ns_id = ns_resp.id();

  const Schema kTableSchema({
      ColumnSchema("key", DataType::INT32, ColumnKind::RANGE_ASC_NULL_FIRST),
      ColumnSchema("v1", DataType::UINT64) });
  const Schema kIndexSchema(
      {ColumnSchema("v1", DataType::UINT64, ColumnKind::RANGE_ASC_NULL_FIRST)});

  constexpr int kNumTables = 3;
  for (int i = 0; i < kNumTables; ++i) {
    const TableName table_name = Format("testtb_pgsql_$0", i);
    ASSERT_OK(CreatePgsqlTable(ns_id, table_name, kTableSchema));

    ListTablesRequestPB list_req;
    list_req.set_name_filter(table_name);
    ListTablesResponsePB tables;
    DoListTables(list_req, &tables);
    ASSERT_EQ(1, tables.tables_size());
    const TableId table_id = tables.tables(0).id();

    CreateTableRequestPB req;
    req.set_indexed_table_id(table_id);
    auto* index_info = req.mutable_index_info();
    index_info->set_indexed_table_id(table_id);
    index_info->set_hash_column_count(1);
    index_info->add_indexed_hash_column_ids(10);
    auto* col = index_info->add_columns();
    col->set_column_name("v1");
    col->set_indexed_column_id(10);
    ASSERT_OK(CreatePgsqlTable(ns_id, Format("testin_pgsql_$0", i), kIndexSchema, &req));
  }

  // The tablegroup contributes a colocation parent table and one colocated user table.
  const TablegroupId kTablegroupId = GetPgsqlTablegroupId(12345, 67890);
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_tablegroup_master_only) = true;
  ASSERT_OK(CreateTablegroup(kTablegroupId, ns_id, ns_name, "" /* tablespace_id */));
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_tablegroup_master_only) = false;
  ASSERT_OK(CreateTablegroupTable(
      ns_id, GetPgsqlTableId(12345, 67891), "testtb_pgsql_colocated", kTablegroupId,
      kTableSchema));

  {
    ListTablesResponsePB tables;
    ASSERT_NO_FATALS(DoListAllTables(&tables));
    ASSERT_EQ(2 * kNumTables + 2 + kNumSystemTables, tables.tables_size());
  }

  {
    DeleteNamespaceRequestPB req;
    DeleteNamespaceResponsePB resp;
    req.set_database_type(YQLDatabase::YQL_DATABASE_PGSQL);
    req.mutable_namespace_()->set_id(ns_id);
    ASSERT_OK(proxy_ddl_->DeleteNamespace(req, &resp, ResetAndGetController()));
    SCOPED_TRACE(resp.DebugString());
    ASSERT_FALSE(resp.has_error());

    IsDeleteNamespaceDoneRequestPB del_req;
    del_req.mutable_namespace_()->set_id(ns_id);
    del_req.mutable_namespace_()->set_database_type(YQLDatabase::YQL_DATABASE_PGSQL);
    ASSERT_OK(DeleteNamespaceWait(del_req));
  }

  {
    ListTablesResponsePB tables;
    ASSERT_NO_FATALS(DoListAllTables(&tables));
    ASSERT_EQ(kNumSystemTables, tables.tables_size());
    CheckTables({ EXPECTED_SYSTEM_TABLES }, tables);
  }
}

TEST_F(MasterTest, TestTablesWithNamespace) {
  const TableName kTableName = "testtb";
  const Schema kTableSchema({
      ColumnSchema("key", DataType::INT32, ColumnKind::RANGE_ASC_NULL_FIRST) });
  ListTablesResponsePB tables;

  // Create a table with default namespace.
  ASSERT_OK(CreateTable(kTableName, kTableSchema));

  ASSERT_NO_FATALS(DoListAllTables(&tables));
  ASSERT_EQ(1 + kNumSystemTables, tables.tables_size());
  CheckTables(
      {
          std::make_tuple(kTableName, default_namespace_name, default_namespace_id,
              USER_TABLE_RELATION),
          EXPECTED_SYSTEM_TABLES
      }, tables);

  // Delete the table.
  ASSERT_OK(DeleteTable(kTableName));

  // List tables, should show 1 table.
  ASSERT_NO_FATALS(DoListAllTables(&tables));
  ASSERT_EQ(kNumSystemTables, tables.tables_size());
  CheckTables(
      {
          EXPECTED_SYSTEM_TABLES
      }, tables);

  // Create a table with the default namespace.
  ASSERT_OK(CreateTable(default_namespace_name, kTableName, kTableSchema));

  ASSERT_NO_FATALS(DoListAllTables(&tables));
  ASSERT_EQ(1 + kNumSystemTables, tables.tables_size());
  CheckTables(
      {
          std::make_tuple(kTableName, default_namespace_name, default_namespace_id,
              USER_TABLE_RELATION),
          EXPECTED_SYSTEM_TABLES
      }, tables);

  // Delete the table.
  ASSERT_OK(DeleteTable(default_namespace_name, kTableName));

  // List tables, should show 1 table.
  ASSERT_NO_FATALS(DoListAllTables(&tables));
  ASSERT_EQ(kNumSystemTables, tables.tables_size());
  CheckTables(
      {
          EXPECTED_SYSTEM_TABLES
      }, tables);

  // Try to create a table with an unknown namespace.
  {
    Status s = CreateTable("nonexistingns", kTableName, kTableSchema);
    ASSERT_TRUE(s.IsNotFound()) << s.ToString();
    ASSERT_STR_CONTAINS(s.ToString(), "YCQL keyspace name not found");
  }

  // List tables, should show 1 table.
  ASSERT_NO_FATALS(DoListAllTables(&tables));
  ASSERT_EQ(kNumSystemTables, tables.tables_size());
  CheckTables(
      {
          EXPECTED_SYSTEM_TABLES
      }, tables);

  const NamespaceName other_ns_name = "testns";

  // Create a new namespace.
  NamespaceId other_ns_id;
  ListNamespacesResponsePB namespaces;
  {
    CreateNamespaceResponsePB resp;
    ASSERT_OK(CreateNamespace(other_ns_name, &resp));
    other_ns_id = resp.id();
  }
  {
    ASSERT_NO_FATALS(DoListAllNamespaces(&namespaces));
    ASSERT_EQ(2 + kNumSystemNamespaces, namespaces.namespaces_size());
    CheckNamespaces(
        {
            EXPECTED_DEFAULT_AND_SYSTEM_NAMESPACES,
            std::make_tuple(other_ns_name, other_ns_id),
        }, namespaces);
  }

  // Create a table with the defined new namespace.
  ASSERT_OK(CreateTable(other_ns_name, kTableName, kTableSchema));

  ASSERT_NO_FATALS(DoListAllTables(&tables));
  ASSERT_EQ(1 + kNumSystemTables, tables.tables_size());
  CheckTables(
      {
          std::make_tuple(kTableName, other_ns_name, other_ns_id, USER_TABLE_RELATION),
          EXPECTED_SYSTEM_TABLES
      }, tables);

  // Delete the table.
  ASSERT_OK(DeleteTable(other_ns_name, kTableName));

  // List tables, should show 1 table.
  ASSERT_NO_FATALS(DoListAllTables(&tables));
  ASSERT_EQ(kNumSystemTables, tables.tables_size());
  CheckTables(
      {
          EXPECTED_SYSTEM_TABLES
      }, tables);

  // Delete the namespace (by NAME).
  {
    DeleteNamespaceRequestPB req;
    DeleteNamespaceResponsePB resp;
    req.mutable_namespace_()->set_name(other_ns_name);
    ASSERT_OK(proxy_ddl_->DeleteNamespace(req, &resp, ResetAndGetController()));
    SCOPED_TRACE(resp.DebugString());
    ASSERT_FALSE(resp.has_error());
  }
  {
    ASSERT_NO_FATALS(DoListAllNamespaces(&namespaces));
    ASSERT_EQ(1 + kNumSystemNamespaces, namespaces.namespaces_size());
    CheckNamespaces(
        {
            EXPECTED_DEFAULT_AND_SYSTEM_NAMESPACES
        }, namespaces);
  }
}

TEST_F(MasterTest, TestNamespaceCreateStates) {
  NamespaceName test_name = "test_pgsql";

  // Don't allow the BG thread to process namespaces.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_hang_on_namespace_transition) = true;

  // Create a new PGSQL namespace.
  CreateNamespaceResponsePB resp;
  NamespaceId nsid;
  ASSERT_OK(CreateNamespaceAsync(test_name, YQLDatabase::YQL_DATABASE_PGSQL, &resp));
  nsid = resp.id();

  // ListNamespaces should not yet show the Namespace, because it's in the PREPARING state.
  ListNamespacesResponsePB namespaces;
  ASSERT_NO_FATALS(DoListAllNamespaces(&namespaces));
  ASSERT_FALSE(FindNamespace(std::make_tuple(test_name, nsid), namespaces));

  // Test that Basic Access is not allowed to a Namespace while INITIALIZING.
  // 1. CANNOT Create a Table on the namespace.
  const Schema kTableSchema({
      ColumnSchema("key", DataType::INT32, ColumnKind::RANGE_ASC_NULL_FIRST) });
  ASSERT_NOK(CreatePgsqlTable(nsid, "test_table", kTableSchema));
  // 2. CANNOT Alter the namespace.
  {
    AlterNamespaceResponsePB alter_resp;
    ASSERT_NOK(AlterNamespace(test_name, nsid, YQLDatabase::YQL_DATABASE_PGSQL,
                              "new_" + test_name, &alter_resp));
    ASSERT_TRUE(alter_resp.has_error());
    ASSERT_EQ(alter_resp.error().code(), MasterErrorPB::IN_TRANSITION_CAN_RETRY);
  }
  // 3. CANNOT Delete the namespace.
  {
    DeleteNamespaceRequestPB req;
    DeleteNamespaceResponsePB resp;
    req.mutable_namespace_()->set_name(test_name);
    req.mutable_namespace_()->set_database_type(YQLDatabase::YQL_DATABASE_PGSQL);
    ASSERT_OK(proxy_ddl_->DeleteNamespace(req, &resp, ResetAndGetController()));
    ASSERT_TRUE(resp.has_error());
    ASSERT_EQ(resp.error().code(), MasterErrorPB::IN_TRANSITION_CAN_RETRY);
  }

  // Finish Namespace create.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_hang_on_namespace_transition) = false;
  ASSERT_OK(CreateNamespaceWait(nsid, YQLDatabase::YQL_DATABASE_PGSQL));

  // Verify that Basic Access to a Namespace is now available.
  // 1. Create a Table within the Schema.
  ASSERT_OK(CreatePgsqlTable(nsid, "test_table", kTableSchema));
  // 2. Alter the namespace.
  {
    AlterNamespaceResponsePB alter_resp;
    ASSERT_OK(AlterNamespace(test_name, nsid, YQLDatabase::YQL_DATABASE_PGSQL,
                             "new_" + test_name, &alter_resp) );
    ASSERT_FALSE(alter_resp.has_error());
  }
  // 3. Delete the namespace.
  {
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_hang_on_namespace_transition) = true;

    DeleteNamespaceRequestPB del_req;
    DeleteNamespaceResponsePB del_resp;
    del_req.mutable_namespace_()->set_name("new_" + test_name);
    del_req.mutable_namespace_()->set_database_type(YQLDatabase::YQL_DATABASE_PGSQL);
    ASSERT_OK(proxy_ddl_->DeleteNamespace(del_req, &del_resp, ResetAndGetController()));
    ASSERT_FALSE(del_resp.has_error());

    // ListNamespaces should not show the Namespace, because it's in the DELETING state.
    ListNamespacesResponsePB namespaces;
    ASSERT_NO_FATALS(DoListAllNamespaces(&namespaces));
    ASSERT_FALSE(FindNamespace(std::make_tuple("new_" + test_name, nsid), namespaces));

    // Resume finishing both [1] the delete and [2] the create.
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_hang_on_namespace_transition) = false;

    // Verify the old namespace finishes deletion.
    IsDeleteNamespaceDoneRequestPB is_del_req;
    is_del_req.mutable_namespace_()->set_id(nsid);
    is_del_req.mutable_namespace_()->set_database_type(YQLDatabase::YQL_DATABASE_PGSQL);
    ASSERT_OK(DeleteNamespaceWait(is_del_req));

    // We should be able to create a namespace with the same NAME at this time.
    ASSERT_OK(CreateNamespaceAsync("new_" + test_name, YQLDatabase::YQL_DATABASE_PGSQL, &resp));
    ASSERT_OK(CreateNamespaceWait(resp.id(), YQLDatabase::YQL_DATABASE_PGSQL));
  }
}

TEST_F(MasterTest, TestNamespaceCreateFailure) {
  NamespaceName test_name = "test_pgsql";

  // Don't allow the BG thread to process namespaces.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_hang_on_namespace_transition) = true;

  // Create a new PGSQL namespace.
  CreateNamespaceResponsePB resp;
  NamespaceId nsid;
  ASSERT_OK(CreateNamespaceAsync(test_name, YQLDatabase::YQL_DATABASE_PGSQL, &resp));
  nsid = resp.id();

  {
    // Public ListNamespaces should not show the Namespace, because it's in the PREPARING state.
    ListNamespacesResponsePB namespace_pb;
    ASSERT_NO_FATALS(DoListAllNamespaces(&namespace_pb));
    ASSERT_FALSE(FindNamespace(std::make_tuple(test_name, nsid), namespace_pb));

    // Internal search of CatalogManager should reveal it's state (debug UI uses this function).
    std::vector<scoped_refptr<NamespaceInfo>> namespace_internal;
    mini_master_->catalog_manager().GetAllNamespaces(&namespace_internal, false);
    auto pos = std::find_if(namespace_internal.begin(), namespace_internal.end(),
                 [&nsid](const scoped_refptr<NamespaceInfo>& ns) {
                   return ns && ns->id() == nsid;
                 });
    ASSERT_NE(pos, namespace_internal.end());
    ASSERT_EQ((*pos)->state(), SysNamespaceEntryPB::PREPARING);
    // Namespace should be in namespace name map to prevent creation races using the same name.
    ASSERT_OK(FindNamespaceByName(YQLDatabase::YQL_DATABASE_PGSQL, test_name));
  }

  // Restart the master (Shutdown kills Namespace BG Thread).
  ASSERT_OK(mini_master_->Restart(true));

  {
    // ListNamespaces should not show the Namespace on restart because it didn't finish.
    ListNamespacesResponsePB namespaces;
    ASSERT_NO_FATALS(DoListAllNamespaces(&namespaces));
    ASSERT_FALSE(FindNamespace(std::make_tuple(test_name, nsid), namespaces));

    // Internal search of CatalogManager should reveal it's DELETING to cleanup any partial apply.
    std::vector<scoped_refptr<NamespaceInfo>> namespace_internal;
    mini_master_->catalog_manager().GetAllNamespaces(&namespace_internal, false);
    auto pos = std::find_if(namespace_internal.begin(), namespace_internal.end(),
        [&nsid](const scoped_refptr<NamespaceInfo>& ns) {
          return ns && ns->id() == nsid;
        });
    ASSERT_NE(pos, namespace_internal.end());
    ASSERT_EQ((*pos)->state(), SysNamespaceEntryPB::DELETING);
    // Namespace should not be in the by name map.
    ASSERT_NOK(FindNamespaceByName(YQLDatabase::YQL_DATABASE_PGSQL, test_name));
  }

  // Resume BG thread work and verify that the Namespace is eventually DELETED internally.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_hang_on_namespace_transition) = false;

  ASSERT_OK(LoggedWaitFor([&]() -> Result<bool> {
    std::vector<scoped_refptr<NamespaceInfo>> namespace_internal;
    mini_master_->catalog_manager().GetAllNamespaces(&namespace_internal, false);
    auto pos = std::find_if(namespace_internal.begin(), namespace_internal.end(),
        [&nsid](const scoped_refptr<NamespaceInfo>& ns) {
          return ns && ns->id() == nsid;
        });
    return pos != namespace_internal.end() && (*pos)->state() == SysNamespaceEntryPB::DELETED;
  }, MonoDelta::FromSeconds(10), "Verify Namespace was DELETED"));

  // Restart the master #2, this round should completely remove the Namespace from memory.
  ASSERT_OK(mini_master_->Restart(true));

  ASSERT_OK(LoggedWaitFor([&]() -> Result<bool> {
    std::vector<scoped_refptr<NamespaceInfo>> namespace_internal;
    mini_master_->catalog_manager().GetAllNamespaces(&namespace_internal, false);
    auto pos = std::find_if(namespace_internal.begin(), namespace_internal.end(),
        [&nsid](const scoped_refptr<NamespaceInfo>& ns) {
          return ns && ns->id() == nsid;
        });
    return pos == namespace_internal.end();
  }, MonoDelta::FromSeconds(10), "Verify Namespace was completely removed"));
}

TEST_F(MasterTest, TestMultipleNamespacesWithSameName) {
  NamespaceName test_name = "test_pgsql";
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_hang_on_namespace_transition) = true;

  // Create a new PGSQL namespace.
  CreateNamespaceResponsePB resp;
  ASSERT_OK(CreateNamespaceAsync(test_name, YQLDatabase::YQL_DATABASE_PGSQL, &resp));
  NamespaceId failure_nsid = resp.id();

  // Restart the master to fail the creation of the first namespace.
  // The loader should enqueue an async deletion task.
  ASSERT_OK(mini_master_->Restart(true));

  // Create the namespace again. The async deletion task for the first namespace shouldn't have run
  // yet due to the test flag.
  ASSERT_OK(CreateNamespaceAsync(test_name, YQLDatabase::YQL_DATABASE_PGSQL, &resp));
  NamespaceId success_nsid = resp.id();

  // There should now be two namespaces with the same name in the system, one in the FAILED state
  // and one in the PREPARING state. Allow the async work to run. The first namespace should be
  // cleaned up and the second namespace should be running.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_hang_on_namespace_transition) = false;
  ASSERT_OK(LoggedWaitFor([&]() -> Result<bool> {
    std::vector<scoped_refptr<NamespaceInfo>> namespace_internal;
    mini_master_->catalog_manager().GetAllNamespaces(&namespace_internal, false);
    bool failure_deleted = false;
    bool success_running = false;
    for (const auto& ns : namespace_internal) {
      if (ns->id() == failure_nsid) {
        failure_deleted = ns->state() == SysNamespaceEntryPB::DELETED;
      } else if (ns->id() == success_nsid) {
        success_running = ns->state() == SysNamespaceEntryPB::RUNNING;
      }
    }
    LOG(INFO) << Format(
        "First namespace is deleted: $0, second namespace is running: $1", failure_deleted,
        success_running);
    return failure_deleted && success_running;
  }, MonoDelta::FromSeconds(15), "Timed out waiting for namespaces to enter expected states."));

  // The by-name map should point to the successfully created namespace.
  auto ns_by_name = ASSERT_RESULT(FindNamespaceByName(YQLDatabase::YQL_DATABASE_PGSQL, test_name));
  ASSERT_EQ(ns_by_name->id(), success_nsid);
}

TEST_F(MasterTest, TestCreateNamespaceRetryAfterPgVerificationFailure) {
  NamespaceName test_name = "test_pgsql";
  CreateNamespaceResponsePB resp;
  ASSERT_OK(CreateNamespace(test_name, YQLDatabase::YQL_DATABASE_PGSQL, &resp));
  NamespaceId failed_nsid = resp.id();

  // Park async cleanup so the retry cannot wait on it. DeleteYsqlDatabaseAsync pauses on this
  // flag; ProcessPendingNamespace for the retry also defers until we clear it.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_hang_on_namespace_transition) = true;
  ASSERT_OK(mini_master_->catalog_manager_impl().TEST_FailNamespacePgVerification(failed_nsid));

  auto failed_ns = ASSERT_RESULT(mini_master_->catalog_manager().FindNamespaceById(failed_nsid));
  ASSERT_EQ(failed_ns->state(), SysNamespaceEntryPB::DELETING);
  ASSERT_NOK(FindNamespaceByName(YQLDatabase::YQL_DATABASE_PGSQL, test_name));

  // Same-id retry is still rejected; the by-id tombstone stays until restart so copied catalog
  // tables are not recreated under the same OID. PG already retries with the next OID.
  CreateNamespaceRequestPB same_id_req;
  same_id_req.set_name(test_name);
  same_id_req.set_database_type(YQLDatabase::YQL_DATABASE_PGSQL);
  same_id_req.set_namespace_id(failed_nsid);
  auto same_id_result = CreateNamespaceAsync(same_id_req);
  ASSERT_NOK(same_id_result);
  ASSERT_TRUE(same_id_result.status().IsAlreadyPresent()) << same_id_result.status();

  // Same-name retry with a new id must succeed immediately, while cleanup is still hung.
  CreateNamespaceResponsePB retry_resp;
  ASSERT_OK(CreateNamespaceAsync(test_name, YQLDatabase::YQL_DATABASE_PGSQL, &retry_resp));
  ASSERT_NE(retry_resp.id(), failed_nsid);
  auto ns_by_name = ASSERT_RESULT(FindNamespaceByName(YQLDatabase::YQL_DATABASE_PGSQL, test_name));
  ASSERT_EQ(ns_by_name->id(), retry_resp.id());

  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_hang_on_namespace_transition) = false;
  ASSERT_OK(CreateNamespaceWait(retry_resp.id(), YQLDatabase::YQL_DATABASE_PGSQL));

  ASSERT_OK(LoggedWaitFor(
      [&]() -> Result<bool> {
        std::vector<scoped_refptr<NamespaceInfo>> namespace_internal;
        mini_master_->catalog_manager().GetAllNamespaces(&namespace_internal, false);
        bool failure_deleted = false;
        bool success_running = false;
        for (const auto& ns : namespace_internal) {
          if (ns->id() == failed_nsid) {
            failure_deleted = ns->state() == SysNamespaceEntryPB::DELETED;
          } else if (ns->id() == retry_resp.id()) {
            success_running = ns->state() == SysNamespaceEntryPB::RUNNING;
          }
        }
        return failure_deleted && success_running;
      },
      MonoDelta::FromSeconds(15), "Timed out waiting for namespaces to enter expected states."));

  ns_by_name = ASSERT_RESULT(FindNamespaceByName(YQLDatabase::YQL_DATABASE_PGSQL, test_name));
  ASSERT_EQ(ns_by_name->id(), retry_resp.id());
}

class LoopedMasterTest : public MasterTest, public testing::WithParamInterface<int> {};
INSTANTIATE_TEST_CASE_P(Loops, LoopedMasterTest, ::testing::Values(10));

TEST_P(LoopedMasterTest, TestNamespaceCreateSysCatalogFailure) {
  NamespaceName test_name = "test_pgsql"; // Reuse name to find errors with delete cleanup.
  CreateNamespaceResponsePB resp;
  DeleteNamespaceRequestPB del_req;
  del_req.mutable_namespace_()->set_name(test_name);
  del_req.mutable_namespace_()->set_database_type(YQLDatabase::YQL_DATABASE_PGSQL);
  IsDeleteNamespaceDoneRequestPB is_del_req;
  is_del_req.mutable_namespace_()->set_name(test_name);
  is_del_req.mutable_namespace_()->set_database_type(YQLDatabase::YQL_DATABASE_PGSQL);

  int failures = 0, created = 0, iter = 0;
  int loops = GetParam();
  LOG(INFO) << "Loops = " << loops;

  std::unordered_set<NamespaceId> previously_created_namespaces;
  // Loop this to cover a spread of random failure situations.
  while (failures < loops) {
    // Inject Frequent failures into sys catalog commit.
    // The below code should eventually succeed but require a lot of restarts.
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_sys_catalog_write_rejection_percentage) = 50;

    LOG(INFO) << "Iteration " << ++iter;

    // There are 4 possibilities for the CreateNamespace call below.

    // 1. CreateNamespace RPC returns not-OK status.
    //    We expect no in-memory state to be persisted.
    // 2. CreateNamespace RPC returns an OK status. Async namespace creation work fails.
    //    We expect the namespace to be present in memory but not in the by name map.
    //    Its status should be FAILED.
    // 3. CreateNamespace RPC returns an OK status. Async namespace creation work succeeds.
    //    We expect the namespace to be present in the maps with the state RUNNING.
    // 4. CreateNamespace RPC returns an OK status. Test times out waiting for async work.
    //    The test doesn't explicitly handle this case and would fail.
    //    There may be a bug in production code related to this case as well.
    //    If the async namespace creation does eventually succeed in CM after pgsql
    //    times out waiting for it, the namespace might not be visible to pgsql
    //    but it will exist in yb-master, preventing the creation of a database with that
    //    name. In this case users will need to delete the database with yb-admin.
    Status s = CreateNamespace(test_name, YQLDatabase::YQL_DATABASE_PGSQL, &resp);
    if (!s.ok()) {
      LOG(INFO) << "CreateNamespace with injected failures: " << s;
      ++failures;
    }

    // Turn off random failures.
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_sys_catalog_write_rejection_percentage) = 0;

    // Internal search of CatalogManager should reveal whether it was partially created.
    std::vector<scoped_refptr<NamespaceInfo>> namespace_internal;
    mini_master_->catalog_manager().GetAllNamespaces(&namespace_internal, false);
    auto new_ns_it = std::find_if(
        namespace_internal.begin(), namespace_internal.end(),
        [&test_name, &previously_created_namespaces](const scoped_refptr<NamespaceInfo>& ns) {
          return ns && ns->name() == test_name && !previously_created_namespaces.contains(ns->id());
        });
    scoped_refptr<NamespaceInfo> new_ns;
    if (new_ns_it != namespace_internal.end()) {
      // Namespace created. We're in case 2, 3, or 4.
      new_ns = (*new_ns_it).get();
      previously_created_namespaces.insert(new_ns->id());
      ASSERT_TRUE(
          new_ns->state() == SysNamespaceEntryPB::RUNNING ||
          new_ns->state() == SysNamespaceEntryPB::PREPARING ||
          new_ns->state() == SysNamespaceEntryPB::FAILED)
          << Format(
                 "Expected RUNNING, PREPARING, or FAILED, got: $0",
                 SysNamespaceEntryPB::State_Name(new_ns->state()));
    }

    // A pgsql connection will only commit state for this new namespace to the pg catalog if
    // CreateNamespace and WaitForCreateNamespaceDone return OK statuses. Therefore if
    // there is a failure in the complete create namespace flow any subsequent DROP DATABASE
    // statement will fail because there is no metadata for the database in the pg catalogs.

    // Because we cannot expect clients to issue a DROP DATABASE in this failure case we must
    // ensure we can handle a subsequent CREATE DATABASE with the same name.
    if (s.ok()) {
      // Case 3.
      ++created;
      DeleteNamespaceResponsePB del_resp;
      ASSERT_OK(proxy_ddl_->DeleteNamespace(del_req, &del_resp, ResetAndGetController()));
      if (del_resp.has_error()) {
        LOG(INFO) << del_resp.error().DebugString();
      }
      ASSERT_FALSE(del_resp.has_error());
      ASSERT_OK(DeleteNamespaceWait(is_del_req));
    } else if (s.IsTimedOut()) {
      // Case 4.
      // The namespace state should be PREPARING, but the CM is responsible for transitioning it to
      // another state so asserting state is PREPARING here introduces a race. For now just fail the
      // test.
      FAIL() << "Timed out waiting for async namespace creation";
    } else {
      // Case 1 or 2.
      LOG(INFO) << "Namespace should not be in by name map, state: "
                << (new_ns ? SysNamespaceEntryPB::State_Name(new_ns->state()) : "n/a");
      ASSERT_NOK(FindNamespaceByName(YQLDatabase::YQL_DATABASE_PGSQL, "default_namespace"));
    }
  }
  ASSERT_EQ(failures, loops);
  LOG(INFO) << "created = " << created;
}

TEST_P(LoopedMasterTest, TestNamespaceDeleteSysCatalogFailure) {
  NamespaceName test_name = "test_pgsql";
  CreateNamespaceResponsePB resp;
  DeleteNamespaceRequestPB del_req;
  DeleteNamespaceResponsePB del_resp;
  del_req.mutable_namespace_()->set_name(test_name);
  del_req.mutable_namespace_()->set_database_type(YQLDatabase::YQL_DATABASE_PGSQL);
  IsDeleteNamespaceDoneRequestPB is_del_req;
  is_del_req.mutable_namespace_()->set_name(test_name);
  is_del_req.mutable_namespace_()->set_database_type(YQLDatabase::YQL_DATABASE_PGSQL);
  int failures = 0, iter = 0;
  int loops = GetParam();
  LOG(INFO) << "Loops = " << loops;

  // Loop this to cover a spread of random failure situations.
  while (failures < loops) {
    // CreateNamespace to setup test
    CreateNamespaceResponsePB resp;
    ASSERT_OK(CreateNamespace(test_name, YQLDatabase::YQL_DATABASE_PGSQL, &resp));

    // The below code should eventually succeed but require a lot of restarts.
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_sys_catalog_write_rejection_percentage) = 50;

    // DeleteNamespace : Inject IO Errors.
    LOG(INFO) << "Iteration " << ++iter;
    bool delete_failed = false;

    ASSERT_OK(proxy_ddl_->DeleteNamespace(del_req, &del_resp, ResetAndGetController()));

    delete_failed = del_resp.has_error();
    if (del_resp.has_error()) {
      LOG(INFO) << "Expected failure: " << del_resp.error().DebugString();
    }

    if (!del_resp.has_error()) {
      Status s = DeleteNamespaceWait(is_del_req);
      ASSERT_FALSE(s.IsTimedOut()) << "Unexpected timeout: " << s;
      WARN_NOT_OK(s, "Expected failure");
      delete_failed = !s.ok();
    }

    // Turn off random failures.
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_sys_catalog_write_rejection_percentage) = 0;

    if (delete_failed) {
      ++failures;
      LOG(INFO) << "Next Delete should succeed";

      // If the namespace delete fails, Ensure that we can restart the delete and it succeeds.
      ASSERT_OK(proxy_ddl_->DeleteNamespace(del_req, &del_resp, ResetAndGetController()));
      ASSERT_FALSE(del_resp.has_error());
      ASSERT_OK(DeleteNamespaceWait(is_del_req));
    }
  }
  ASSERT_EQ(failures, loops);
}

TEST_F(MasterTest, TestFullTableName) {
  const TableName kTableName = "testtb";
  const Schema kTableSchema({
      ColumnSchema("key", DataType::INT32, ColumnKind::RANGE_ASC_NULL_FIRST) });
  ListTablesResponsePB tables;

  // Create a table with the default namespace.
  ASSERT_OK(CreateTable(default_namespace_name, kTableName, kTableSchema));

  ASSERT_NO_FATALS(DoListAllTables(&tables));
  ASSERT_EQ(1 + kNumSystemTables, tables.tables_size());
  CheckTables(
      {
          std::make_tuple(kTableName, default_namespace_name, default_namespace_id,
              USER_TABLE_RELATION),
          EXPECTED_SYSTEM_TABLES
      }, tables);

  const NamespaceName other_ns_name = "testns";

  // Create a new namespace.
  NamespaceId other_ns_id;
  ListNamespacesResponsePB namespaces;
  {
    CreateNamespaceResponsePB resp;
    ASSERT_OK(CreateNamespace(other_ns_name, &resp));
    other_ns_id = resp.id();
  }
  {
    ASSERT_NO_FATALS(DoListAllNamespaces(&namespaces));
    ASSERT_EQ(2 + kNumSystemNamespaces, namespaces.namespaces_size());
    CheckNamespaces(
        {
            EXPECTED_DEFAULT_AND_SYSTEM_NAMESPACES,
            std::make_tuple(other_ns_name, other_ns_id)
        }, namespaces);
  }

  // Create a table with the defined new namespace.
  ASSERT_OK(CreateTable(other_ns_name, kTableName, kTableSchema));

  ASSERT_NO_FATALS(DoListAllTables(&tables));
  ASSERT_EQ(2 + kNumSystemTables, tables.tables_size());
  CheckTables(
      {
          std::make_tuple(kTableName, default_namespace_name, default_namespace_id,
              USER_TABLE_RELATION),
          std::make_tuple(kTableName, other_ns_name, other_ns_id, USER_TABLE_RELATION),
          EXPECTED_SYSTEM_TABLES
      }, tables);

  // Test ListTables() for one particular namespace.
  // There are 2 tables now: 'default_namespace::testtb' and 'testns::testtb'.
  ASSERT_NO_FATALS(DoListAllTables(&tables, default_namespace_name));
  ASSERT_EQ(1, tables.tables_size());
  CheckTables(
      {
          std::make_tuple(kTableName, default_namespace_name, default_namespace_id,
              USER_TABLE_RELATION),
      }, tables);

  ASSERT_NO_FATALS(DoListAllTables(&tables, other_ns_name));
  ASSERT_EQ(1, tables.tables_size());
  CheckTables(
      {
          std::make_tuple(kTableName, other_ns_name, other_ns_id, USER_TABLE_RELATION)
      }, tables);

  // Check that nothing's changed (still have 3 tables).
  ASSERT_NO_FATALS(DoListAllTables(&tables));
  ASSERT_EQ(2 + kNumSystemTables, tables.tables_size());
  CheckTables(
      {
          std::make_tuple(kTableName, other_ns_name, other_ns_id, USER_TABLE_RELATION),
          std::make_tuple(kTableName, default_namespace_name, default_namespace_id,
              USER_TABLE_RELATION),
          EXPECTED_SYSTEM_TABLES
      }, tables);

  // Delete the table in the namespace 'testns'.
  ASSERT_OK(DeleteTable(other_ns_name, kTableName));

  ASSERT_NO_FATALS(DoListAllTables(&tables));
  ASSERT_EQ(1 + kNumSystemTables, tables.tables_size());
  CheckTables(
      {
          std::make_tuple(kTableName, default_namespace_name, default_namespace_id,
              USER_TABLE_RELATION),
          EXPECTED_SYSTEM_TABLES
      }, tables);

  // Try to delete the table from wrong namespace (table 'default_namespace::testtbl').
  {
    DeleteTableRequestPB req;
    DeleteTableResponsePB resp;
    req.mutable_table()->set_table_name(kTableName);
    req.mutable_table()->mutable_namespace_()->set_name(other_ns_name);
    ASSERT_OK(proxy_ddl_->DeleteTable(req, &resp, ResetAndGetController()));
    SCOPED_TRACE(resp.DebugString());
    ASSERT_TRUE(resp.has_error());
    ASSERT_EQ(resp.error().code(), MasterErrorPB::OBJECT_NOT_FOUND);
    ASSERT_EQ(resp.error().status().code(), AppStatusPB::NOT_FOUND);
    auto status = StatusFromPB(resp.error().status());
    ASSERT_EQ(MasterError(status), MasterErrorPB::OBJECT_NOT_FOUND);
  }

  // Delete the table.
  ASSERT_OK(DeleteTable(default_namespace_name, kTableName));

  // List tables, should show only system tables.
  ASSERT_NO_FATALS(DoListAllTables(&tables));
  ASSERT_EQ(kNumSystemTables, tables.tables_size());
  CheckTables(
      {
          EXPECTED_SYSTEM_TABLES
      }, tables);

  // Delete the namespace (by NAME).
  {
    DeleteNamespaceRequestPB req;
    DeleteNamespaceResponsePB resp;
    req.mutable_namespace_()->set_name(other_ns_name);
    ASSERT_OK(proxy_ddl_->DeleteNamespace(req, &resp, ResetAndGetController()));
    SCOPED_TRACE(resp.DebugString());
    ASSERT_FALSE(resp.has_error());
  }
  {
    ASSERT_NO_FATALS(DoListAllNamespaces(&namespaces));
    ASSERT_EQ(1 + kNumSystemNamespaces, namespaces.namespaces_size());
    CheckNamespaces(
        {
            EXPECTED_DEFAULT_AND_SYSTEM_NAMESPACES
        }, namespaces);
  }
}

TEST_F(MasterTest, TestGetTableSchema) {
  // Create a new namespace.
  const NamespaceName other_ns_name = "testns";
  NamespaceId other_ns_id;
  ListNamespacesResponsePB namespaces;
  {
    CreateNamespaceResponsePB resp;
    ASSERT_OK(CreateNamespace(other_ns_name, &resp));
    other_ns_id = resp.id();
  }
  {
    ASSERT_NO_FATALS(DoListAllNamespaces(&namespaces));
    ASSERT_EQ(2 + kNumSystemNamespaces, namespaces.namespaces_size());
    CheckNamespaces(
        {
            EXPECTED_DEFAULT_AND_SYSTEM_NAMESPACES,
            std::make_tuple(other_ns_name, other_ns_id),
        }, namespaces);
  }

  // Create a table with the defined new namespace.
  const TableName kTableName = "testtb";
  const Schema kTableSchema({
      ColumnSchema("key", DataType::INT32, ColumnKind::RANGE_ASC_NULL_FIRST) });
  ASSERT_OK(CreateTable(other_ns_name, kTableName, kTableSchema));

  ListTablesResponsePB tables;
  ASSERT_NO_FATALS(DoListAllTables(&tables));
  ASSERT_EQ(1 + kNumSystemTables, tables.tables_size());
  CheckTables(
      {
          std::make_tuple(kTableName, other_ns_name, other_ns_id, USER_TABLE_RELATION),
          EXPECTED_SYSTEM_TABLES
      }, tables);

  TableId table_id;
  for (int i = 0; i < tables.tables_size(); ++i) {
    if (tables.tables(i).name() == kTableName) {
        table_id = tables.tables(i).id();
        break;
    }
  }

  ASSERT_FALSE(table_id.empty()) << "Couldn't get table id for table " << kTableName;

  // Check GetTableSchema().
  {
    GetTableSchemaRequestPB req;
    GetTableSchemaResponsePB resp;
    req.mutable_table()->set_table_name(kTableName);
    req.mutable_table()->mutable_namespace_()->set_name(other_ns_name);

    // Check the request.
    ASSERT_OK(proxy_ddl_->GetTableSchema(req, &resp, ResetAndGetController()));

    // Check the responsed data.
    SCOPED_TRACE(resp.DebugString());
    ASSERT_FALSE(resp.has_error());
    ASSERT_TRUE(resp.has_table_type());
    ASSERT_TRUE(resp.has_create_table_done());
    // SchemaPB schema.
    ASSERT_TRUE(resp.has_schema());
    ASSERT_EQ(1, resp.schema().columns_size());
    ASSERT_EQ(Schema::first_column_id(), resp.schema().columns(0).id());
    ASSERT_EQ("key", resp.schema().columns(0).name());
    ASSERT_EQ(INT32, resp.schema().columns(0).type().main());
    ASSERT_TRUE(resp.schema().columns(0).is_key());
    ASSERT_FALSE(resp.schema().columns(0).is_nullable());
    ASSERT_EQ(1, resp.schema().columns(0).sorting_type());
    // PartitionSchemaPB partition_schema.
    ASSERT_TRUE(resp.has_partition_schema());
    ASSERT_EQ(resp.partition_schema().hash_schema(), PartitionSchemaPB::MULTI_COLUMN_HASH_SCHEMA);
    // TableIdentifierPB identifier.
    ASSERT_TRUE(resp.has_identifier());
    ASSERT_TRUE(resp.identifier().has_table_name());
    ASSERT_EQ(kTableName, resp.identifier().table_name());
    ASSERT_TRUE(resp.identifier().has_table_id());
    ASSERT_EQ(table_id, resp.identifier().table_id());
    ASSERT_TRUE(resp.identifier().has_namespace_());
    ASSERT_TRUE(resp.identifier().namespace_().has_name());
    ASSERT_EQ(other_ns_name, resp.identifier().namespace_().name());
    ASSERT_TRUE(resp.identifier().namespace_().has_id());
    ASSERT_EQ(other_ns_id, resp.identifier().namespace_().id());
  }

  // Delete the table in the namespace 'testns'.
  ASSERT_OK(DeleteTable(other_ns_name, kTableName));

  // List tables, should show only system tables.
  ASSERT_NO_FATALS(DoListAllTables(&tables));
  ASSERT_EQ(kNumSystemTables, tables.tables_size());
  CheckTables(
      {
          EXPECTED_SYSTEM_TABLES
      }, tables);

  // Delete the namespace (by NAME).
  {
    DeleteNamespaceRequestPB req;
    DeleteNamespaceResponsePB resp;
    req.mutable_namespace_()->set_name(other_ns_name);
    ASSERT_OK(proxy_ddl_->DeleteNamespace(req, &resp, ResetAndGetController()));
    SCOPED_TRACE(resp.DebugString());
    ASSERT_FALSE(resp.has_error());
  }
  {
    ASSERT_NO_FATALS(DoListAllNamespaces(&namespaces));
    ASSERT_EQ(1 + kNumSystemNamespaces, namespaces.namespaces_size());
    CheckNamespaces(
        {
            EXPECTED_DEFAULT_AND_SYSTEM_NAMESPACES
        }, namespaces);
  }
}

TEST_F(MasterTest, TestFailedMasterRestart) {
  TearDown();

  mini_master_.reset(new MiniMaster(Env::Default(), GetTestPath("Master-test"),
                                    AllocateFreePort(), AllocateFreePort(), 0));
  ASSERT_NOK(mini_master_->Start(true));
  // Restart master should succeed.
  ASSERT_OK(mini_master_->Start());
}

TEST_F(MasterTest, TestNetworkErrorOnFirstRun) {
  TearDown();
  mini_master_.reset(new MiniMaster(Env::Default(), GetTestPath("Master-test"),
                                    AllocateFreePort(), AllocateFreePort(), 0));
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_simulate_port_conflict_error) = true;
  ASSERT_NOK(mini_master_->Start());
  // Instance file should be properly initialized, but consensus metadata is not initialized.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_simulate_port_conflict_error) = false;
  // Restarting master should succeed.
  ASSERT_OK(mini_master_->Start());
}

TEST_F(MasterTest, TestMasterAddressInBroadcastAddress) {
  // Test the scenario where master_address exists in broadcast_addresses
  // but not in rpc_bind_addresses.
  std::vector<std::string> master_addresses = {"127.0.0.51"};
  std::vector<std::string> rpc_bind_addresses = {"127.0.0.52"};
  std::vector<std::string> broadcast_addresses = {"127.0.0.51"};

  TearDown();
  mini_master_.reset(new MiniMaster(Env::Default(), GetTestPath("Master-test"),
                                    AllocateFreePort(), AllocateFreePort(), 0));
  mini_master_->SetCustomAddresses(
      master_addresses, rpc_bind_addresses, broadcast_addresses);
  ASSERT_OK(mini_master_->Start());
}

TEST_F(MasterTest, TestMasterAddressNotInRpcAndBroadcastAddress) {
  // Test the scenario where master_address does not exist in either
  // broadcast_addresses or rpc_bind_addresses.
  std::vector<std::string> master_addresses = {"127.0.0.51"};
  std::vector<std::string> rpc_bind_addresses = {"127.0.0.52"};
  std::vector<std::string> broadcast_addresses = {"127.0.0.53"};

  TearDown();
  mini_master_.reset(new MiniMaster(Env::Default(), GetTestPath("Master-test"),
                                    AllocateFreePort(), AllocateFreePort(), 0));
  mini_master_->SetCustomAddresses(
      master_addresses, rpc_bind_addresses, broadcast_addresses);
  ASSERT_NOK(mini_master_->Start());
}

namespace {

void GetTableSchema(const char* table_name,
                    const char* namespace_name,
                    const Schema* kSchema,
                    const MasterDdlProxy& proxy,
                    CountDownLatch* started,
                    AtomicBool* done) {
  GetTableSchemaRequestPB req;
  GetTableSchemaResponsePB resp;
  req.mutable_table()->set_table_name(table_name);
  req.mutable_table()->mutable_namespace_()->set_name(namespace_name);

  started->CountDown();
  while (!done->Load()) {
    RpcController controller;

    CHECK_OK(proxy.GetTableSchema(req, &resp, &controller));
    SCOPED_TRACE(resp.DebugString());

    // There are two possible outcomes:
    //
    // 1. GetTableSchema() happened before CreateTable(): we expect to see a
    //    TABLE_NOT_FOUND error.
    // 2. GetTableSchema() happened after CreateTable(): we expect to see the
    //    full table schema.
    //
    // Any other outcome is an error.
    if (resp.has_error()) {
      CHECK_EQ(MasterErrorPB::OBJECT_NOT_FOUND, resp.error().code());
    } else {
      Schema receivedSchema;
      CHECK_OK(SchemaFromPB(resp.schema(), &receivedSchema));
      CHECK(kSchema->Equals(receivedSchema)) <<
          Format("$0 not equal to $1",
                 kSchema->ToString(), receivedSchema.ToString());
    }
  }
}

} // namespace

// The catalog manager had a bug wherein GetTableSchema() interleaved with
// CreateTable() could expose intermediate uncommitted state to clients. This
// test ensures that bug does not regress.
TEST_F(MasterTest, TestGetTableSchemaIsAtomicWithCreateTable) {
  const char *kTableName = "testtb";
  const Schema kTableSchema({
      ColumnSchema("key", DataType::INT32, ColumnKind::RANGE_ASC_NULL_FIRST),
      ColumnSchema("v1", DataType::UINT64),
      ColumnSchema("v2", DataType::STRING) });

  CountDownLatch started(1);
  AtomicBool done(false);

  // Kick off a thread that calls GetTableSchema() in a loop.
  scoped_refptr<Thread> t;
  ASSERT_OK(Thread::Create("test", "test",
                           &GetTableSchema, kTableName, default_namespace_name.c_str(),
                           &kTableSchema, std::cref(*proxy_ddl_), &started, &done, &t));

  // Only create the table after the thread has started.
  started.Wait();
  ASSERT_OK(CreateTable(kTableName, kTableSchema));

  done.Store(true);
  t->Join();
}

class NamespaceTest : public MasterTest, public testing::WithParamInterface<YQLDatabase> {};

TEST_P(NamespaceTest, RenameNamespace) {
  ListNamespacesResponsePB namespaces;

  // Check default namespace.
  {
    ASSERT_NO_FATALS(DoListAllNamespaces(&namespaces));
    // Including system namespace.
    ASSERT_EQ(1 + kNumSystemNamespaces, namespaces.namespaces_size());
    CheckNamespaces(
        {
            EXPECTED_DEFAULT_AND_SYSTEM_NAMESPACES
        }, namespaces);
  }

  // Create a new namespace.
  const NamespaceName other_ns_name = "testns";
  NamespaceId other_ns_id;
  {
    CreateNamespaceResponsePB resp;
    ASSERT_OK(CreateNamespace(other_ns_name, GetParam() /* database_type */, &resp));
    other_ns_id = resp.id();
  }
  {
    ASSERT_NO_FATALS(DoListAllNamespaces(&namespaces));
    // Including system namespace.
    ASSERT_EQ(2 + kNumSystemNamespaces, namespaces.namespaces_size());
    CheckNamespaces(
        {
            EXPECTED_DEFAULT_AND_SYSTEM_NAMESPACES,
            std::make_tuple(other_ns_name, other_ns_id),
        }, namespaces);
  }

  // Rename the namespace
  const NamespaceName other_ns_new_name = "testns_newname";
  {
    AlterNamespaceResponsePB resp;
    ASSERT_OK(AlterNamespace(
        other_ns_name, other_ns_id, std::nullopt /* database_type */, other_ns_new_name, &resp));
  }
  {
    ASSERT_NO_FATALS(DoListAllNamespaces(&namespaces));
    // Including system namespace.
    ASSERT_EQ(2 + kNumSystemNamespaces, namespaces.namespaces_size());
    CheckNamespaces(
        {
            EXPECTED_DEFAULT_AND_SYSTEM_NAMESPACES,
            std::make_tuple(other_ns_new_name, other_ns_id),
        }, namespaces);
  }
}

INSTANTIATE_TEST_CASE_P(
    DatabaseType, NamespaceTest,
    ::testing::Values(YQLDatabase::YQL_DATABASE_CQL, YQLDatabase::YQL_DATABASE_PGSQL));

Result<scoped_refptr<NamespaceInfo>> MasterTest::FindNamespaceByName(
    YQLDatabase db_type, const std::string& name) {
  NamespaceIdentifierPB ns_idpb;
  ns_idpb.set_name(name);
  ns_idpb.set_database_type(db_type);
  return mini_master_->catalog_manager().FindNamespace(ns_idpb);
}

class MasterStartUpTest : public YBTest {
 public:
  std::unique_ptr<MiniMaster> CreateMiniMaster(std::string fs_root) {
    return std::make_unique<MiniMaster>(
        Env::Default(), std::move(fs_root), AllocateFreePort(), AllocateFreePort(),
        /* index */ 0);
  }
};

TEST_F(MasterStartUpTest, JoinExistingClusterWithoutMasterAddresses) {
  // Confirm the master enters shell mode with:
  //     master_addresses.empty() == true
  //     master_join_existing_universe == true
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_master_join_existing_universe) = true;
  auto fs_root = GetTestPath("Master");
  auto mini_master = CreateMiniMaster(fs_root);
  mini_master->set_pass_master_addresses(false);
  ASSERT_OK(mini_master->Start());
  auto cleanup = ScopeExit([&mini_master] { mini_master->Shutdown(); });
  ASSERT_TRUE(mini_master->master()->IsShellMode());
}

TEST_F(MasterStartUpTest, JoinExistingClusterWithMasterAddresses) {
  // Confirm the master enters shell mode with:
  //     master_addresses.empty() == false
  //     master_join_existing_universe == true
  auto fs_root = GetTestPath("Master1");
  auto mini_master = CreateMiniMaster(fs_root);
  ASSERT_OK(mini_master->Start());
  auto cleanup = ScopeExit([&mini_master] { mini_master->Shutdown(); });
  // Confirm the master does not enter shell mode without the flag passed.
  // The MiniMaster class by default sets master_addresses for a new master.
  ASSERT_FALSE(mini_master->master()->IsShellMode());
  // Delete the system catalog tablet and restart the master so the master runs through the
  // initialization logic again.
  mini_master->Shutdown();
  ASSERT_OK(Env::Default()->DeleteRecursively(fs_root));
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_master_join_existing_universe) = true;
  ASSERT_OK(mini_master->Start());
  ASSERT_TRUE(mini_master->master()->IsShellMode());
}

TEST_F(MasterStartUpTest, JoinExistingClusterUnsetWithoutMasterAddresses) {
  // Confirm the master enters shell mode with:
  //     master_addresses.empty() == true
  //     master_join_existing_universe == false
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_master_join_existing_universe) = false;
  auto fs_root = GetTestPath("Master");
  auto mini_master = CreateMiniMaster(fs_root);
  mini_master->set_pass_master_addresses(false);
  ASSERT_OK(mini_master->Start());
  auto cleanup = ScopeExit([&mini_master] { mini_master->Shutdown(); });
  ASSERT_TRUE(mini_master->master()->IsShellMode());
}

TEST_F(MasterTest, TestGetClosestLiveTserver) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_tserver_unresponsive_timeout_ms) = 5 * 60 * 1000;

  bool local_ts = false;
  auto& catalog_manager = mini_master_->catalog_manager();
  auto result = catalog_manager.GetClosestLiveTserver(&local_ts);
  // No valid tservers.
  ASSERT_NOK(result);
  ASSERT_FALSE(local_ts);

  uint32 tserver_idx = 1;
  auto add_tserver = [this, &tserver_idx](
                         const std::string& uuid, std::string&& cloud, std::string&& region,
                         std::string&& zone, std::string&& host) -> Status {
    TSToMasterCommonPB common;
    TSRegistrationPB registration;
    common.mutable_ts_instance()->set_permanent_uuid(Format(uuid));
    common.mutable_ts_instance()->set_instance_seqno(0);
    const auto address = MakeHostPortPB(std::move(host), 1000 + tserver_idx++);
    *registration.mutable_common()->add_broadcast_addresses() = address;
    *registration.mutable_common()->add_private_rpc_addresses() = address;
    *registration.mutable_common()->mutable_cloud_info() =
        MakeCloudInfoPB(std::move(cloud), std::move(region), std::move(zone));
    RETURN_NOT_OK(SendHeartbeat(common, registration));
    return Status::OK();
  };

  // Default placement is cloud1, region1, zone.
  // Add tserver in different cloud.
  {
    const auto tserver1_uuid = "uuid-1";
    ASSERT_OK(add_tserver(tserver1_uuid, "cloud2", "region0", "zone", "host1"));
    auto closest_tserver = ASSERT_RESULT(catalog_manager.GetClosestLiveTserver(&local_ts));
    ASSERT_EQ(closest_tserver->permanent_uuid(), tserver1_uuid);
    ASSERT_FALSE(local_ts);
  }

  // Add tserver in same cloud, different region.
  {
    const auto tserver2_uuid = "uuid-2";
    ASSERT_OK(add_tserver(tserver2_uuid, "cloud1", "region2", "zone", "host1"));
    auto closest_tserver = ASSERT_RESULT(catalog_manager.GetClosestLiveTserver(&local_ts));
    ASSERT_EQ(closest_tserver->permanent_uuid(), tserver2_uuid);
    ASSERT_FALSE(local_ts);
  }

  // Add tserver in same cloud, same region, different zone.
  {
    const auto tserver3_uuid = "uuid-3";
    ASSERT_OK(add_tserver(tserver3_uuid, "cloud1", "region1", "zone2", "host1"));
    auto closest_tserver = ASSERT_RESULT(catalog_manager.GetClosestLiveTserver(&local_ts));
    ASSERT_EQ(closest_tserver->permanent_uuid(), tserver3_uuid);
  }

  // Add tserver in same cloud, same region, same zone, different host.
  {
    const auto tserver4_uuid = "uuid-4";
    ASSERT_OK(add_tserver(tserver4_uuid, "cloud1", "region1", "zone", "host1"));
    auto closest_tserver = ASSERT_RESULT(catalog_manager.GetClosestLiveTserver(&local_ts));
    ASSERT_EQ(closest_tserver->permanent_uuid(), tserver4_uuid);
    ASSERT_FALSE(local_ts);
  }

  // Add tserver in same host as master.
  {
    ServerRegistrationPB master_registration;
    ASSERT_OK(mini_master_->master()->GetMasterRegistration(&master_registration));
    auto master_host = master_registration.private_rpc_addresses().begin()->host();
    const auto tserver5_uuid = "uuid-5";
    ASSERT_OK(add_tserver(tserver5_uuid, "cloud1", "region1", "zone", std::move(master_host)));
    auto closest_tserver = ASSERT_RESULT(catalog_manager.GetClosestLiveTserver(&local_ts));
    ASSERT_EQ(closest_tserver->permanent_uuid(), tserver5_uuid);
    ASSERT_TRUE(local_ts);
  }
}

namespace {

// Mock tserver::TabletServerAdminServiceIf client for testing master's ClientUpgradeYsql RPC
class FakeTabletServerAdminService : public tserver::TabletServerAdminServiceIf {
 public:
  explicit FakeTabletServerAdminService(const scoped_refptr<MetricEntity>& entity)
      : tserver::TabletServerAdminServiceIf(entity) {}

  void set_upgrade_status(Status s) {
    std::lock_guard l(mutex_);
    upgrade_status_ = std::move(s);
  }

  int upgrade_call_count() const {
    std::lock_guard l(mutex_);
    return upgrade_call_count_;
  }

  bool last_use_single_connection() const {
    std::lock_guard l(mutex_);
    return last_use_single_connection_;
  }

  void UpgradeYsql(
      const tserver::UpgradeYsqlRequestPB* req,
      tserver::UpgradeYsqlResponsePB* resp,
      rpc::RpcContext context) override {
    Status to_return;
    {
      std::lock_guard l(mutex_);
      ++upgrade_call_count_;
      last_use_single_connection_ = req->use_single_connection();
      to_return = upgrade_status_;
    }
    if (!to_return.ok()) {
      auto* error = resp->mutable_error();
      error->set_code(tserver::TabletServerErrorPB::UNKNOWN_ERROR);
      StatusToPB(to_return, error->mutable_status());
    }
    context.RespondSuccess();
  }

  // registering unused methods or else FakeTabletServerAdminService is a
  // virtual interface and cannot be instantiated
  #define UNUSED_TS_ADMIN_METHOD(Method, ReqType, RespType)                                  \
  void Method(const ReqType*, RespType*, rpc::RpcContext context) override {               \
    context.RespondFailure(                                                                \
        STATUS(NotSupported, #Method " is not implemented in FakeTabletServerAdminService")); \
  }

  UNUSED_TS_ADMIN_METHOD(CreateTablet, tserver::CreateTabletRequestPB,
                         tserver::CreateTabletResponsePB)
  UNUSED_TS_ADMIN_METHOD(PrepareDeleteTransactionTablet,
                         tserver::PrepareDeleteTransactionTabletRequestPB,
                         tserver::PrepareDeleteTransactionTabletResponsePB)
  UNUSED_TS_ADMIN_METHOD(DeleteTablet, tserver::DeleteTabletRequestPB,
                         tserver::DeleteTabletResponsePB)
  UNUSED_TS_ADMIN_METHOD(AlterSchema, tablet::ChangeMetadataRequestPB,
                         tserver::ChangeMetadataResponsePB)
  UNUSED_TS_ADMIN_METHOD(GetSafeTime, tserver::GetSafeTimeRequestPB,
                         tserver::GetSafeTimeResponsePB)
  UNUSED_TS_ADMIN_METHOD(BackfillIndex, tserver::BackfillIndexRequestPB,
                         tserver::BackfillIndexResponsePB)
  UNUSED_TS_ADMIN_METHOD(TableBackfillChunk, tserver::TableBackfillChunkRequestPB,
                         tserver::TableBackfillChunkResponsePB)
  UNUSED_TS_ADMIN_METHOD(BackfillDone, tablet::ChangeMetadataRequestPB,
                         tserver::ChangeMetadataResponsePB)
  UNUSED_TS_ADMIN_METHOD(MarkNonConcurrentIndexDone, tablet::ChangeMetadataRequestPB,
                         tserver::ChangeMetadataResponsePB)
  UNUSED_TS_ADMIN_METHOD(FlushTablets, tserver::FlushTabletsRequestPB,
                         tserver::FlushTabletsResponsePB)
  UNUSED_TS_ADMIN_METHOD(AlterTabletTier, tserver::AlterTabletTierRequestPB,
                         tserver::AlterTabletTierResponsePB)
  UNUSED_TS_ADMIN_METHOD(GetTabletTierInfo, tserver::GetTabletTierInfoRequestPB,
                         tserver::GetTabletTierInfoResponsePB)
  UNUSED_TS_ADMIN_METHOD(CountIntents, tserver::CountIntentsRequestPB,
                         tserver::CountIntentsResponsePB)
  UNUSED_TS_ADMIN_METHOD(AddTableToTablet, tserver::AddTableToTabletRequestPB,
                         tserver::AddTableToTabletResponsePB)
  UNUSED_TS_ADMIN_METHOD(RemoveTableFromTablet,
                         tserver::RemoveTableFromTabletRequestPB,
                         tserver::RemoveTableFromTabletResponsePB)
  UNUSED_TS_ADMIN_METHOD(SplitTablet, tablet::SplitTabletRequestPB,
                         tserver::SplitTabletResponsePB)
  UNUSED_TS_ADMIN_METHOD(WaitForYsqlBackendsCatalogVersion,
                         tserver::WaitForYsqlBackendsCatalogVersionRequestPB,
                         tserver::WaitForYsqlBackendsCatalogVersionResponsePB)
  UNUSED_TS_ADMIN_METHOD(UpdateTransactionTablesVersion,
                         tserver::UpdateTransactionTablesVersionRequestPB,
                         tserver::UpdateTransactionTablesVersionResponsePB)
  UNUSED_TS_ADMIN_METHOD(ApplyXClusterGuardedInfoIfNewer,
                         tserver::ApplyXClusterGuardedInfoIfNewerRequestPB,
                         tserver::ApplyXClusterGuardedInfoIfNewerResponsePB)
  UNUSED_TS_ADMIN_METHOD(CloneTablet, tablet::CloneTabletRequestPB,
                         tserver::CloneTabletResponsePB)
  UNUSED_TS_ADMIN_METHOD(ClonePgSchema, tserver::ClonePgSchemaRequestPB,
                         tserver::ClonePgSchemaResponsePB)
  UNUSED_TS_ADMIN_METHOD(EnableDbConns, tserver::EnableDbConnsRequestPB,
                         tserver::EnableDbConnsResponsePB)
  UNUSED_TS_ADMIN_METHOD(TestRetry, tserver::TestRetryRequestPB,
                         tserver::TestRetryResponsePB)
  UNUSED_TS_ADMIN_METHOD(GetPgSocketDir, tserver::GetPgSocketDirRequestPB,
                         tserver::GetPgSocketDirResponsePB)
  UNUSED_TS_ADMIN_METHOD(GetActiveRbsInfo, tserver::GetActiveRbsInfoRequestPB,
                         tserver::GetActiveRbsInfoResponsePB)
  UNUSED_TS_ADMIN_METHOD(ClearRocksDBCache, tserver::ClearRocksDBCacheRequestPB,
                         tserver::ClearRocksDBCacheResponsePB)
#undef UNUSED_TS_ADMIN_METHOD

 private:
  mutable std::mutex mutex_;
  Status upgrade_status_ GUARDED_BY(mutex_) = Status::OK();
  int upgrade_call_count_ GUARDED_BY(mutex_) = 0;
  bool last_use_single_connection_ GUARDED_BY(mutex_) = false;
};

struct FakeTserver {
  std::unique_ptr<rpc::Messenger> messenger;
  rpc::ThreadPoolPtr thread_pool;
  scoped_refptr<rpc::ServicePool> service_pool;
  FakeTabletServerAdminService* service = nullptr;  // owned by service_pool
  HostPort host_port;

  ~FakeTserver() {
    if (messenger) {
      messenger->UnregisterAllServices();
    }
    if (service_pool) {
      service_pool->Shutdown();
    }
    if (messenger) {
      messenger->Shutdown();
    }
  }
};

Result<std::unique_ptr<FakeTserver>> StartFakeTserver(
    const scoped_refptr<MetricEntity>& metric_entity) {
  auto fake = std::make_unique<FakeTserver>();
  rpc::MessengerBuilder builder("fake_tserver");
  builder.set_metric_entity(metric_entity);
  fake->messenger = VERIFY_RESULT(builder.Build());

  Endpoint bound_endpoint;
  RETURN_NOT_OK(fake->messenger->ListenAddress(
      rpc::CreateConnectionContextFactory<rpc::YBInboundConnectionContext>(),
      Endpoint(), &bound_endpoint));
  fake->host_port = HostPort::FromBoundEndpoint(bound_endpoint);

  fake->thread_pool = std::make_shared<rpc::ThreadPool>(rpc::ThreadPoolOptions{
      .name = "fake_tserver",
      .max_workers = 2,
  });

  auto service = std::make_unique<FakeTabletServerAdminService>(metric_entity);
  fake->service = service.get();
  const std::string service_name = service->service_name();
  fake->service_pool = make_scoped_refptr<rpc::ServicePool>(
      /* max_tasks= */ 50, [pool = fake->thread_pool](auto) { return pool; },
      &fake->messenger->scheduler(), std::move(service), fake->messenger->metric_entity());
  RETURN_NOT_OK(fake->messenger->RegisterService(service_name, fake->service_pool));
  RETURN_NOT_OK(fake->messenger->StartAcceptor());
  return fake;
}

}  // namespace

class MasterTestClientUpgradeYsql : public MasterTest {
 protected:
  // Heartbeats a tserver record into the master so GetClosestLiveTserver will
  // return a descriptor pointing at `host_port`.
  Status RegisterFakeTserverViaHeartbeat(const std::string& uuid, const HostPort& host_port) {
    TSToMasterCommonPB common;
    common.mutable_ts_instance()->set_permanent_uuid(uuid);
    common.mutable_ts_instance()->set_instance_seqno(0);

    auto address = MakeHostPortPB(std::string(host_port.host()), host_port.port());
    TSRegistrationPB registration;
    *registration.mutable_common()->add_broadcast_addresses() = address;
    *registration.mutable_common()->add_private_rpc_addresses() = address;
    *registration.mutable_common()->mutable_cloud_info() =
        MakeCloudInfoPB("cloud1", "region1", "zone");

    return ResultToStatus(SendHeartbeat(std::move(common), std::move(registration)));
  }

  ClientUpgradeYsqlResponsePB CallClientUpgradeYsql(bool use_single_connection) {
    rpc::ProxyCache proxy_cache(client_messenger_.get());
    MasterAdminProxy admin_proxy(&proxy_cache, mini_master_->bound_rpc_addr());

    ClientUpgradeYsqlRequestPB req;
    req.set_use_single_connection(use_single_connection);
    ClientUpgradeYsqlResponsePB resp;
    EXPECT_OK(admin_proxy.ClientUpgradeYsql(req, &resp, ResetAndGetController()));
    return resp;
  }
};

TEST_F(MasterTestClientUpgradeYsql, NoLiveTservers) {
  // With no tservers registered, GetClosestLiveTserver returns NotFound; the
  // master should surface that back to the client rather than crashing.
  auto resp = CallClientUpgradeYsql(/* use_single_connection= */ false);
  ASSERT_TRUE(resp.has_error());
  auto status = StatusFromPB(resp.error().status());
  ASSERT_TRUE(status.IsNotFound()) << status;
}

TEST_F(MasterTestClientUpgradeYsql, ForwardsToClosestTserver) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_tserver_unresponsive_timeout_ms) = 5 * 60 * 1000;

  auto fake = ASSERT_RESULT(StartFakeTserver(mini_master_->master()->metric_entity()));
  ASSERT_OK(RegisterFakeTserverViaHeartbeat("fake-ts-uuid", fake->host_port));

  auto resp = CallClientUpgradeYsql(/* use_single_connection= */ true);

  ASSERT_FALSE(resp.has_error()) << StatusFromPB(resp.error().status());
  ASSERT_EQ(fake->service->upgrade_call_count(), 1);
  ASSERT_TRUE(fake->service->last_use_single_connection());
}

TEST_F(MasterTestClientUpgradeYsql, PropagatesTserverError) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_tserver_unresponsive_timeout_ms) = 5 * 60 * 1000;

  auto fake = ASSERT_RESULT(StartFakeTserver(mini_master_->master()->metric_entity()));
  fake->service->set_upgrade_status(STATUS(InvalidArgument, "ysql upgrade failed in test"));
  ASSERT_OK(RegisterFakeTserverViaHeartbeat("fake-ts-uuid", fake->host_port));

  auto resp = CallClientUpgradeYsql(/* use_single_connection= */ false);

  ASSERT_TRUE(resp.has_error());
  auto status = StatusFromPB(resp.error().status());
  ASSERT_TRUE(status.IsInvalidArgument()) << status;
  ASSERT_STR_CONTAINS(status.message().ToBuffer(), "ysql upgrade failed in test");
  ASSERT_EQ(fake->service->upgrade_call_count(), 1);
}

TEST_F(MasterTest, RefreshYsqlLeaseWithoutRegistration) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_enable_ysql_operation_lease) = true;

  const char* kTsUUID = "my-ts-uuid";
  auto lease_client = MasterYsqlLeaseClient{std::move(*proxy_ysql_lease_)};
  auto result = lease_client.RefreshYsqlLease(
      kTsUUID, 1, MonoTime::Now().GetDeltaSinceMin().ToMilliseconds(), {});
  ASSERT_NOK(result);
  ASSERT_TRUE(result.status().IsNotFound());
}

TEST_F(MasterTest, RefreshYsqlLease) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_enable_ysql_operation_lease) = true;
  const std::string kTsUUID = "ts-uuid1";
  constexpr uint64_t kSeqno = 1;

  auto reg_resp1 = ASSERT_RESULT(SendNewTSRegistrationHeartbeat(kTsUUID, kSeqno));
  ASSERT_FALSE(reg_resp1.needs_reregister());

  auto lease_client = MasterYsqlLeaseClient{std::move(*proxy_ysql_lease_)};
  auto lease_refresh_send_time_ms = MonoTime::Now().GetDeltaSinceMin().ToMilliseconds();
  auto info =
      ASSERT_RESULT(lease_client.RefreshYsqlLease(kTsUUID, kSeqno, lease_refresh_send_time_ms, {}));
  ASSERT_TRUE(info.new_lease());
  ASSERT_EQ(info.lease_epoch(), 1);
  ASSERT_GT(
      info.lease_expiry_time_ms(),
      lease_refresh_send_time_ms);

  // todo(zdrudi): but we need to do this and check the bootstrap entries...
  // Refresh lease again. Since we omitted current lease epoch, master leader should still say this
  // is a new lease.
  info =
      ASSERT_RESULT(lease_client.RefreshYsqlLease(kTsUUID, kSeqno, lease_refresh_send_time_ms, {}));
  ASSERT_TRUE(info.new_lease());
  ASSERT_EQ(info.lease_epoch(), 2);
  ASSERT_GT(info.lease_expiry_time_ms(), lease_refresh_send_time_ms);

  // Refresh lease again. We included current lease epoch but it's incorrect.
  info = ASSERT_RESULT(
      lease_client.RefreshYsqlLease(kTsUUID, kSeqno, lease_refresh_send_time_ms, 0));
  ASSERT_TRUE(info.new_lease());
  ASSERT_EQ(info.lease_epoch(), 3);
  ASSERT_GT(info.lease_expiry_time_ms(), lease_refresh_send_time_ms);

  // Refresh lease again. Current lease epoch is correct so master leader should not set new lease
  // bit.
  info = ASSERT_RESULT(
      lease_client.RefreshYsqlLease(kTsUUID, kSeqno, lease_refresh_send_time_ms, 3));
  ASSERT_FALSE(info.new_lease());
  ASSERT_GT(info.lease_expiry_time_ms(), lease_refresh_send_time_ms);
}

TEST_F(MasterTest, RelinquishLease) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_enable_ysql_operation_lease) = true;
  const std::string kTsUUID = "ts-uuid1";
  constexpr uint64_t kSeqno1 = 1;
  auto reg_resp1 = ASSERT_RESULT(SendNewTSRegistrationHeartbeat(kTsUUID, kSeqno1));
  ASSERT_FALSE(reg_resp1.needs_reregister());

  auto lease_client = MasterYsqlLeaseClient{std::move(*proxy_ysql_lease_)};
  auto info1 = ASSERT_RESULT(lease_client.RefreshYsqlLease(
      kTsUUID, kSeqno1, MonoTime::Now().GetDeltaSinceMin().ToMilliseconds(), {}));
  ASSERT_TRUE(info1.new_lease());
  ASSERT_EQ(info1.lease_epoch(), 1);

  ASSERT_OK(lease_client.RelinquishYsqlLease(kTsUUID, kSeqno1));
  auto list_ts = ASSERT_RESULT(cluster_client_->ListTabletServers());
  ASSERT_EQ(list_ts.servers_size(), 1);
  ASSERT_FALSE(list_ts.servers(0).lease_info().is_live());

  // We should be able to get a new lease for a new instance of the ts.
  constexpr uint64_t kSeqno2 = 2;
  auto reg_resp2 = ASSERT_RESULT(SendNewTSRegistrationHeartbeat(kTsUUID, kSeqno2));
  ASSERT_FALSE(reg_resp2.needs_reregister());
  auto info2 = ASSERT_RESULT(lease_client.RefreshYsqlLease(
      kTsUUID, kSeqno2, MonoTime::Now().GetDeltaSinceMin().ToMilliseconds(), {}));
  ASSERT_TRUE(info2.new_lease());
  ASSERT_EQ(info2.lease_epoch(), 2);
}

TEST_F(MasterTest, RelinquishLeaseOfReplacedTS) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_enable_ysql_operation_lease) = true;
  const std::string kTsUUID = "ts-uuid1";
  constexpr uint64_t kSeqno1 = 1;
  auto reg_resp1 = ASSERT_RESULT(SendNewTSRegistrationHeartbeat(kTsUUID, kSeqno1));
  ASSERT_FALSE(reg_resp1.needs_reregister());

  auto lease_client = MasterYsqlLeaseClient{std::move(*proxy_ysql_lease_)};
  auto info1 = ASSERT_RESULT(lease_client.RefreshYsqlLease(
      kTsUUID, kSeqno1, MonoTime::Now().GetDeltaSinceMin().ToMilliseconds(), {}));
  ASSERT_TRUE(info1.new_lease());
  ASSERT_EQ(info1.lease_epoch(), 1);

  // Simulate a second ts process replacing the first.
  constexpr uint64_t kSeqno2 = 2;
  auto reg_resp2 = ASSERT_RESULT(SendNewTSRegistrationHeartbeat(kTsUUID, kSeqno2));
  ASSERT_FALSE(reg_resp2.needs_reregister());
  auto info2 = ASSERT_RESULT(lease_client.RefreshYsqlLease(
      kTsUUID, kSeqno2, MonoTime::Now().GetDeltaSinceMin().ToMilliseconds(), {}));
  ASSERT_TRUE(info2.new_lease());
  ASSERT_EQ(info2.lease_epoch(), 2);

  // Send relinquish lease request from the first ts instance.
  auto status = lease_client.RelinquishYsqlLease(kTsUUID, kSeqno1);
  ASSERT_NOK(status);
  ASSERT_STR_CONTAINS(
      status.ToString(), "Relinquish lease request for a replaced tserver instance");
}

Result<TSHeartbeatResponsePB> MasterTest::SendHeartbeat(
    TSToMasterCommonPB common, std::optional<TSRegistrationPB> registration,
    std::optional<TabletReportPB> report) {
  SysClusterConfigEntryPB config =
      VERIFY_RESULT(mini_master_->catalog_manager().GetClusterConfig());
  auto universe_uuid = config.universe_uuid();

  TSHeartbeatRequestPB req;
  TSHeartbeatResponsePB resp;
  req.mutable_common()->Swap(&common);
  if (registration) {
    req.mutable_registration()->Swap(&registration.value());
  }
  if (report) {
    req.mutable_tablet_report()->Swap(&report.value());
  }
  req.set_universe_uuid(universe_uuid);
  RETURN_NOT_OK(proxy_heartbeat_->TSHeartbeat(req, &resp, ResetAndGetController()));
  if (resp.has_error()) {
    return StatusFromPB(resp.error().status());
  }
  return resp;
}

Result<TSHeartbeatResponsePB> MasterTest::SendNewTSRegistrationHeartbeat(
    const std::string& uuid, int64_t instance_seqno) {
  TSRegistrationPB reg;
  *reg.mutable_common()->add_private_rpc_addresses() =
      MakeHostPortPB("localhost", 1000 + registered_ts_count_);
  *reg.mutable_common()->add_http_addresses() =
      MakeHostPortPB("localhost", 2000 + registered_ts_count_);
  *reg.mutable_resources() = master::ResourcesPB();

  TSToMasterCommonPB common;
  common.mutable_ts_instance()->set_permanent_uuid(uuid);
  common.mutable_ts_instance()->set_instance_seqno(instance_seqno);
  auto result = SendHeartbeat(common, reg);
  if (result.ok()) {
    registered_ts_count_++;
  }
  return result;
}

Result<TSHeartbeatResponsePB> MasterTest::SendYsqlDbOldestPinnedReadTimesHeartbeat(
    const std::string& uuid, int64_t instance_seqno,
    const std::map<PgOid, HybridTime>& pins) {
  SysClusterConfigEntryPB config =
      VERIFY_RESULT(mini_master_->catalog_manager().GetClusterConfig());
  TSHeartbeatRequestPB req;
  TSHeartbeatResponsePB resp;
  req.mutable_common()->mutable_ts_instance()->set_permanent_uuid(uuid);
  req.mutable_common()->mutable_ts_instance()->set_instance_seqno(instance_seqno);
  req.set_universe_uuid(config.universe_uuid());
  for (const auto& [db_oid, pin] : pins) {
    (*req.mutable_ts_ysql_db_oldest_pinned_read_times())[db_oid]
        .set_db_level_oldest_read_time(pin.ToPB());
  }
  RETURN_NOT_OK(proxy_heartbeat_->TSHeartbeat(req, &resp, ResetAndGetController()));
  if (resp.has_error()) {
    return StatusFromPB(resp.error().status());
  }
  return resp;
}

docdb::HistoryCutoff MasterTest::SysCatalogAllowedHistoryCutoff() {
  return mini_master_->catalog_manager_impl().AllowedHistoryCutoffProvider(
      mini_master_->tablet_peer()->tablet_metadata().get());
}

Status MasterTest::PublishYsqlHistoryRetentionPin() {
  const auto initial_delay_secs = FLAGS_initial_tserver_registration_duration_secs;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_initial_tserver_registration_duration_secs) = 0;
  auto& catalog_manager = mini_master_->catalog_manager_impl();
  auto status =
      catalog_manager.PersistYsqlHistoryRetentionPin(catalog_manager.GetLeaderEpochInternal());
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_initial_tserver_registration_duration_secs) =
      initial_delay_secs;
  return status;
}

TEST(YsqlDbPinIndexTest, MinAcrossTservers) {
  YsqlDbPinIndex index;
  index.Update("ts1", {}, {{1001, HybridTime(100)}, {1002, HybridTime(200)}});
  index.Update("ts2", {}, {{1001, HybridTime(50)}});

  OrderedDbOidToHybridTimeMap expected{{1001, HybridTime(50)}, {1002, HybridTime(200)}};
  ASSERT_EQ(index.Get(), expected);
}

// A tserver's new report replaces its previous one: moved pins move, missing dbs drop out, new dbs
// appear, untouched dbs stay.
TEST(YsqlDbPinIndexTest, ReportReplacesPreviousReport) {
  YsqlDbPinIndex index;
  OrderedDbOidToHybridTimeMap first{
      {1001, HybridTime(100)}, {1002, HybridTime(200)}, {1004, HybridTime(400)}};
  OrderedDbOidToHybridTimeMap second{
      {1001, HybridTime(150)}, {1003, HybridTime(300)}, {1004, HybridTime(400)}};
  index.Update("ts1", {}, first);
  index.Update("ts1", first, second);

  ASSERT_EQ(index.Get(), second);
}

// Two tservers pinning the same time are two entries, so dropping one keeps the minimum.
TEST(YsqlDbPinIndexTest, EqualPinsAreCountedPerTserver) {
  YsqlDbPinIndex index;
  OrderedDbOidToHybridTimeMap pins{{1001, HybridTime(100)}};
  index.Update("ts1", {}, pins);
  index.Update("ts2", {}, pins);

  index.Remove("ts1", pins);
  ASSERT_EQ(index.Get(), pins);

  index.Remove("ts2", pins);
  ASSERT_TRUE(index.Get().empty());
}

TEST(YsqlDbPinIndexTest, MinRisesWhenOldestHolderLeaves) {
  YsqlDbPinIndex index;
  OrderedDbOidToHybridTimeMap ts1_pins{{1001, HybridTime(50)}};
  index.Update("ts1", {}, ts1_pins);
  index.Update("ts2", {}, {{1001, HybridTime(100)}});

  index.Update("ts1", ts1_pins, {});

  OrderedDbOidToHybridTimeMap expected{{1001, HybridTime(100)}};
  ASSERT_EQ(index.Get(), expected);
}

TEST(YsqlDbPinIndexTest, ClearDropsEverything) {
  YsqlDbPinIndex index;
  index.Update("ts1", {}, {{1001, HybridTime(100)}});

  index.Clear();
  ASSERT_TRUE(index.Get().empty());

  // Entries added after a clear are not mixed with the cleared ones.
  index.Update("ts1", {}, {{1001, HybridTime(200)}});
  OrderedDbOidToHybridTimeMap expected{{1001, HybridTime(200)}};
  ASSERT_EQ(index.Get(), expected);
}

// Pins reported by a single ts are echoed back in the response as the cluster-wide pins.
TEST_F(MasterTest, YsqlDbOldestPinnedReadTimesHeartbeatRoundTrip) {
  const std::string kTsUUID = "ts-pins-1";
  constexpr int64_t kSeqno = 1;
  ASSERT_RESULT(SendNewTSRegistrationHeartbeat(kTsUUID, kSeqno));

  auto resp = ASSERT_RESULT(SendYsqlDbOldestPinnedReadTimesHeartbeat(
      kTsUUID, kSeqno, {{1001, HybridTime(100)}, {1002, HybridTime(200)}}));
  const auto& pins = resp.cluster_ysql_db_oldest_pinned_read_times();
  ASSERT_EQ(pins.size(), 2);
  EXPECT_EQ(pins.at(1001).db_level_oldest_read_time(), HybridTime(100).ToPB());
  EXPECT_EQ(pins.at(1002).db_level_oldest_read_time(), HybridTime(200).ToPB());
}

// A heartbeat's pin map fully replaces the pins reported by the previous heartbeat, so a db drops
// out of the cluster-wide pins once no live ts reports it.
TEST_F(MasterTest, YsqlDbOldestPinnedReadTimesReplacePreviousPins) {
  const std::string kTsUUID = "ts-pins-1";
  constexpr int64_t kSeqno = 1;
  ASSERT_RESULT(SendNewTSRegistrationHeartbeat(kTsUUID, kSeqno));

  ASSERT_RESULT(SendYsqlDbOldestPinnedReadTimesHeartbeat(
      kTsUUID, kSeqno, {{1001, HybridTime(100)}, {1002, HybridTime(200)}}));

  // db 1001's pin moves forward, db 1002 no longer has a pin, and db 1003 is newly pinned.
  auto resp = ASSERT_RESULT(SendYsqlDbOldestPinnedReadTimesHeartbeat(
      kTsUUID, kSeqno, {{1001, HybridTime(150)}, {1003, HybridTime(300)}}));

  const auto& pins = resp.cluster_ysql_db_oldest_pinned_read_times();
  ASSERT_EQ(pins.size(), 2);
  ASSERT_EQ(pins.at(1001).db_level_oldest_read_time(), HybridTime(150).ToPB());
  ASSERT_EQ(pins.at(1003).db_level_oldest_read_time(), HybridTime(300).ToPB());
  ASSERT_EQ(pins.count(1002), 0) << "db 1002's pin should have been dropped";
}

// An invalid HybridTime in a heartbeat's pin map is ignored rather than pinning the db.
TEST_F(MasterTest, YsqlDbOldestPinnedReadTimesIgnoresInvalidHybridTime) {
  const std::string kTsUUID = "ts-pins-1";
  constexpr int64_t kSeqno = 1;
  ASSERT_RESULT(SendNewTSRegistrationHeartbeat(kTsUUID, kSeqno));

  auto resp = ASSERT_RESULT(SendYsqlDbOldestPinnedReadTimesHeartbeat(
      kTsUUID, kSeqno, {{1001, HybridTime(100)}, {1002, HybridTime::kInvalid}}));

  const auto& pins = resp.cluster_ysql_db_oldest_pinned_read_times();
  ASSERT_EQ(pins.size(), 1);
  ASSERT_EQ(pins.at(1001).db_level_oldest_read_time(), HybridTime(100).ToPB());
  ASSERT_EQ(pins.count(1002), 0);
}

// After a master restart with persist_tserver_registry, cluster pins are not ready until every
// live tserver has heartbeated at least once.
TEST_F(MasterTest, YsqlDbPinsWaitForAllLiveTserversAfterRestart) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_persist_tserver_registry) = true;
  const std::string kTs1 = "ts-pins-1", kTs2 = "ts-pins-2";
  ASSERT_RESULT(SendNewTSRegistrationHeartbeat(kTs1, 1));
  ASSERT_RESULT(SendNewTSRegistrationHeartbeat(kTs2, 1));

  // Reload the persisted tserver registry into fresh descriptors. Their per-leader-term pin
  // heartbeat markers are intentionally not persisted.
  ASSERT_OK(mini_master_->Restart(true));

  auto resp = ASSERT_RESULT(SendYsqlDbOldestPinnedReadTimesHeartbeat(
      kTs1, 1, {{1001, HybridTime(100)}}));
  EXPECT_FALSE(resp.cluster_ysql_db_pins_ready());

  resp = ASSERT_RESULT(SendYsqlDbOldestPinnedReadTimesHeartbeat(
      kTs2, 1, {{1001, HybridTime(50)}}));
  EXPECT_TRUE(resp.cluster_ysql_db_pins_ready());
  ASSERT_EQ(resp.cluster_ysql_db_oldest_pinned_read_times().at(1001).db_level_oldest_read_time(),
            HybridTime(50).ToPB());
}

// Without persist_tserver_registry the leader has no list of live tservers to wait for, so cluster
// pins are not ready until initial_tserver_registration_duration_secs has elapsed since election.
TEST_F(MasterTest, YsqlDbPinsWaitForRegistrationWindowWithoutPersistence) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_persist_tserver_registry) = false;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_initial_tserver_registration_duration_secs) = 3600;
  const std::string kTs1 = "ts-pins-1";
  ASSERT_RESULT(SendNewTSRegistrationHeartbeat(kTs1, 1));

  auto resp = ASSERT_RESULT(SendYsqlDbOldestPinnedReadTimesHeartbeat(
      kTs1, 1, {{1001, HybridTime(100)}}));
  EXPECT_FALSE(resp.cluster_ysql_db_pins_ready());

  ANNOTATE_UNPROTECTED_WRITE(FLAGS_initial_tserver_registration_duration_secs) = 0;
  resp = ASSERT_RESULT(SendYsqlDbOldestPinnedReadTimesHeartbeat(
      kTs1, 1, {{1001, HybridTime(100)}}));
  EXPECT_TRUE(resp.cluster_ysql_db_pins_ready());
}

// The response carries the global min per db across all live tservers.
// When a ts clears its pin via an empty heartbeat, the cluster min rises to the remaining ts.
TEST_F(MasterTest, YsqlDbOldestPinnedReadTimesGlobalMin) {
  const std::string kTs1 = "ts-pins-1", kTs2 = "ts-pins-2";
  ASSERT_RESULT(SendNewTSRegistrationHeartbeat(kTs1, 1));
  ASSERT_RESULT(SendNewTSRegistrationHeartbeat(kTs2, 1));

  ASSERT_RESULT(SendYsqlDbOldestPinnedReadTimesHeartbeat(kTs1, 1, {{1001, HybridTime(100)}}));
  // ts2's heartbeat response aggregates over both tservers.
  auto resp = ASSERT_RESULT(SendYsqlDbOldestPinnedReadTimesHeartbeat(
      kTs2, 1, {{1001, HybridTime(50)}}));
  ASSERT_EQ(resp.cluster_ysql_db_oldest_pinned_read_times().at(1001).db_level_oldest_read_time(),
            HybridTime(50).ToPB());

  ASSERT_RESULT(SendYsqlDbOldestPinnedReadTimesHeartbeat(kTs1, 1, {{1001, HybridTime(100)}}));
  resp = ASSERT_RESULT(SendYsqlDbOldestPinnedReadTimesHeartbeat(kTs2, 1, {}));
  ASSERT_EQ(resp.cluster_ysql_db_oldest_pinned_read_times().at(1001).db_level_oldest_read_time(),
            HybridTime(100).ToPB());
}

// The pg catalog tables live in the sys catalog tablet's cotables, so they are the part of the
// tablet held back by a pin. The docdb metadata rows, governed by the primary cutoff, are not.
TEST_F(MasterTest, SysCatalogHistoryCutoffRespectsPin) {
  constexpr int32_t kRetentionSec = 60;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_timestamp_syscatalog_history_retention_interval_sec) =
      kRetentionSec;
  const std::string kTsUUID = "ts-pins-1";
  ASSERT_RESULT(SendNewTSRegistrationHeartbeat(kTsUUID, 1));

  // Older than the static retention window, so the pin is what binds.
  const auto pin = mini_master_->Now().AddSeconds(-10 * kRetentionSec);
  ASSERT_RESULT(SendYsqlDbOldestPinnedReadTimesHeartbeat(kTsUUID, 1, {{1001, pin}}));

  const auto cutoff = SysCatalogAllowedHistoryCutoff();

  EXPECT_EQ(cutoff.cotables_cutoff_ht, pin);
  EXPECT_GT(cutoff.primary_cutoff_ht, pin);
}

// A pin older than db_history_retention_pin_max_txn_age_sec is clamped up to the hard cap, so one
// stuck transaction cannot retain catalog history indefinitely.
TEST_F(MasterTest, SysCatalogHistoryCutoffCapsPinAge) {
  constexpr int32_t kRetentionSec = 60;
  constexpr int32_t kHardCapSec = 600;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_timestamp_syscatalog_history_retention_interval_sec) =
      kRetentionSec;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_db_history_retention_pin_max_txn_age_sec) = kHardCapSec;
  const std::string kTsUUID = "ts-pins-1";
  ASSERT_RESULT(SendNewTSRegistrationHeartbeat(kTsUUID, 1));

  const auto pin = mini_master_->Now().AddSeconds(-100 * kHardCapSec);
  ASSERT_RESULT(SendYsqlDbOldestPinnedReadTimesHeartbeat(kTsUUID, 1, {{1001, pin}}));

  const auto cutoff = SysCatalogAllowedHistoryCutoff();
  EXPECT_EQ(
      cutoff.cotables_cutoff_ht,
      cutoff.primary_cutoff_ht.AddSeconds(kRetentionSec - kHardCapSec));
}

// Only the leader sees the pins tservers report, so every master honors the pin the leader
// published to the sys catalog. This is what a follower compacts against.
TEST_F(MasterTest, SysCatalogHistoryCutoffRespectsPublishedPin) {
  constexpr int32_t kRetentionSec = 60;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_timestamp_syscatalog_history_retention_interval_sec) =
      kRetentionSec;
  const std::string kTsUUID = "ts-pins-1";
  ASSERT_RESULT(SendNewTSRegistrationHeartbeat(kTsUUID, 1));

  const auto pin = mini_master_->Now().AddSeconds(-10 * kRetentionSec);
  ASSERT_RESULT(SendYsqlDbOldestPinnedReadTimesHeartbeat(kTsUUID, 1, {{1001, pin}}));
  ASSERT_OK(PublishYsqlHistoryRetentionPin());

  // No live ts reports the pin anymore, so only the published row is holding the catalog back.
  ASSERT_RESULT(SendYsqlDbOldestPinnedReadTimesHeartbeat(kTsUUID, 1, {}));
  EXPECT_EQ(SysCatalogAllowedHistoryCutoff().cotables_cutoff_ht, pin);

  // Publishing the now empty aggregate releases the catalog again.
  ASSERT_OK(PublishYsqlHistoryRetentionPin());
  auto cutoff = SysCatalogAllowedHistoryCutoff();
  EXPECT_EQ(cutoff.cotables_cutoff_ht, cutoff.primary_cutoff_ht);
}

// A master must honor the published pin from the moment it can compact, so it is loaded during
// startup rather than waited for from a heartbeat.
TEST_F(MasterTest, SysCatalogHistoryCutoffLoadsPublishedPinOnStartup) {
  constexpr int32_t kRetentionSec = 60;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_timestamp_syscatalog_history_retention_interval_sec) =
      kRetentionSec;
  const std::string kTsUUID = "ts-pins-1";
  ASSERT_RESULT(SendNewTSRegistrationHeartbeat(kTsUUID, 1));

  const auto pin = mini_master_->Now().AddSeconds(-10 * kRetentionSec);
  ASSERT_RESULT(SendYsqlDbOldestPinnedReadTimesHeartbeat(kTsUUID, 1, {{1001, pin}}));
  ASSERT_OK(PublishYsqlHistoryRetentionPin());

  ASSERT_OK(mini_master_->Restart(true));

  EXPECT_EQ(SysCatalogAllowedHistoryCutoff().cotables_cutoff_ht, pin);
}

TEST_F(MasterTest, SysCatalogHistoryCutoffIgnoresPinsWhenFeatureDisabled) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_enable_db_history_retention_pins) = false;
  constexpr int32_t kRetentionSec = 60;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_timestamp_syscatalog_history_retention_interval_sec) =
      kRetentionSec;
  const std::string kTsUUID = "ts-pins-1";
  ASSERT_RESULT(SendNewTSRegistrationHeartbeat(kTsUUID, 1));

  const auto pin = mini_master_->Now().AddSeconds(-10 * kRetentionSec);
  ASSERT_RESULT(SendYsqlDbOldestPinnedReadTimesHeartbeat(kTsUUID, 1, {{1001, pin}}));

  const auto cutoff = SysCatalogAllowedHistoryCutoff();
  EXPECT_EQ(cutoff.cotables_cutoff_ht, cutoff.primary_cutoff_ht);
}

// A ts that has been marked unresponsive no longer contributes to the cluster min.
TEST_F(MasterTest, YsqlDbOldestPinnedReadTimesExcludesDeadTserver) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_tserver_unresponsive_timeout_ms) = 3000;
  const std::string kTs1 = "ts-pins-1", kTs2 = "ts-pins-2";
  ASSERT_RESULT(SendNewTSRegistrationHeartbeat(kTs1, 1));
  ASSERT_RESULT(SendNewTSRegistrationHeartbeat(kTs2, 1));

  ASSERT_RESULT(SendYsqlDbOldestPinnedReadTimesHeartbeat(kTs1, 1, {{1001, HybridTime(50)}}));

  // Stop heartbeating ts1; keep ts2 alive until the master marks ts1 unresponsive.
  ASSERT_OK(WaitFor([&]() -> Result<bool> {
    RETURN_NOT_OK(SendYsqlDbOldestPinnedReadTimesHeartbeat(kTs2, 1, {{1001, HybridTime(100)}}));
    return mini_master_->master()->ts_manager()->NumLiveDescriptors() == 1;
  }, MonoDelta::FromSeconds(30), "ts1 marked unresponsive"));

  auto resp = ASSERT_RESULT(SendYsqlDbOldestPinnedReadTimesHeartbeat(
      kTs2, 1, {{1001, HybridTime(100)}}));
  ASSERT_EQ(resp.cluster_ysql_db_oldest_pinned_read_times().at(1001).db_level_oldest_read_time(),
            HybridTime(100).ToPB())
      << "dead ts1's older pin must not affect the cluster min";
}

// A tserver that was marked unresponsive contributes again once it heartbeats, also when it
// reports the same pins as before.
TEST_F(MasterTest, YsqlDbOldestPinnedReadTimesReturningTserverCountsAgain) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_tserver_unresponsive_timeout_ms) = 3000;
  const std::string kTs1 = "ts-pins-1", kTs2 = "ts-pins-2";
  ASSERT_RESULT(SendNewTSRegistrationHeartbeat(kTs1, 1));
  ASSERT_RESULT(SendNewTSRegistrationHeartbeat(kTs2, 1));

  ASSERT_RESULT(SendYsqlDbOldestPinnedReadTimesHeartbeat(kTs1, 1, {{1001, HybridTime(50)}}));
  ASSERT_OK(WaitFor([&]() -> Result<bool> {
    RETURN_NOT_OK(SendYsqlDbOldestPinnedReadTimesHeartbeat(kTs2, 1, {{1001, HybridTime(100)}}));
    return mini_master_->master()->ts_manager()->NumLiveDescriptors() == 1;
  }, MonoDelta::FromSeconds(30), "ts1 marked unresponsive"));

  ASSERT_RESULT(SendYsqlDbOldestPinnedReadTimesHeartbeat(kTs1, 1, {{1001, HybridTime(50)}}));
  auto resp = ASSERT_RESULT(SendYsqlDbOldestPinnedReadTimesHeartbeat(
      kTs2, 1, {{1001, HybridTime(100)}}));
  ASSERT_EQ(resp.cluster_ysql_db_oldest_pinned_read_times().at(1001).db_level_oldest_read_time(),
            HybridTime(50).ToPB());
}

// A tserver replaced by a new instance registering at its address no longer contributes to the
// cluster min.
TEST_F(MasterTest, YsqlDbOldestPinnedReadTimesExcludesReplacedTserver) {
  const std::string kTs1 = "ts-pins-1", kTs2 = "ts-pins-2";
  ASSERT_RESULT(SendNewTSRegistrationHeartbeat(kTs1, 1));
  ASSERT_RESULT(SendNewTSRegistrationHeartbeat(kTs2, 1));
  ASSERT_RESULT(SendYsqlDbOldestPinnedReadTimesHeartbeat(kTs1, 1, {{1001, HybridTime(50)}}));
  ASSERT_RESULT(SendYsqlDbOldestPinnedReadTimesHeartbeat(kTs2, 1, {{1001, HybridTime(100)}}));

  // ts1 registered at the first SendNewTSRegistrationHeartbeat address.
  TSToMasterCommonPB common;
  common.mutable_ts_instance()->set_permanent_uuid("ts-pins-3");
  common.mutable_ts_instance()->set_instance_seqno(2);
  TSRegistrationPB reg;
  *reg.mutable_common()->add_private_rpc_addresses() = MakeHostPortPB("localhost", 1000);
  *reg.mutable_common()->add_http_addresses() = MakeHostPortPB("localhost", 2000);
  *reg.mutable_resources() = master::ResourcesPB();
  ASSERT_RESULT(SendHeartbeat(common, reg));

  auto resp = ASSERT_RESULT(SendYsqlDbOldestPinnedReadTimesHeartbeat(
      kTs2, 1, {{1001, HybridTime(100)}}));
  ASSERT_EQ(resp.cluster_ysql_db_oldest_pinned_read_times().at(1001).db_level_oldest_read_time(),
            HybridTime(100).ToPB())
      << "replaced ts1's older pin must not affect the cluster min";
}

TEST_F(MasterTest, TestQosMaxDbCount) {
  // Set a low limit for testing.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_enable_qos) = true;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_qos_max_db_count) = 3;

  CreateNamespaceResponsePB resp;

  // Template databases should not count toward the limit.
  ASSERT_OK(CreatePgsqlNamespace(
      "template0", GetPgsqlNamespaceId(kPgFirstNormalObjectId + 100), &resp));
  // Also create "template1" -- both should be excluded.
  ASSERT_OK(CreatePgsqlNamespace(
      "template1", GetPgsqlNamespaceId(kPgFirstNormalObjectId + 101), &resp));

  // Create databases up to the limit (limit = 3, current non-template count = 0).
  ASSERT_OK(CreatePgsqlNamespace(
      "db1", GetPgsqlNamespaceId(kPgFirstNormalObjectId + 1), &resp));
  ASSERT_OK(CreatePgsqlNamespace(
      "db2", GetPgsqlNamespaceId(kPgFirstNormalObjectId + 2), &resp));
  ASSERT_OK(CreatePgsqlNamespace(
      "db3", GetPgsqlNamespaceId(kPgFirstNormalObjectId + 3), &resp));

  // The next creation should fail.
  Status s = CreatePgsqlNamespace(
      "db4", GetPgsqlNamespaceId(kPgFirstNormalObjectId + 4), &resp);
  ASSERT_TRUE(s.IsInvalidArgument()) << s;
  ASSERT_STR_CONTAINS(s.message().ToBuffer(), "Too many databases");

  // Increasing the limit should allow creation again.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_qos_max_db_count) = 4;
  ASSERT_OK(CreatePgsqlNamespace(
      "db4", GetPgsqlNamespaceId(kPgFirstNormalObjectId + 4), &resp));

  // Disabling QoS should remove the limit.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_enable_qos) = false;
  ASSERT_OK(CreatePgsqlNamespace(
      "db5", GetPgsqlNamespaceId(kPgFirstNormalObjectId + 5), &resp));

  // Re-enable QoS; setting limit to 0 should also disable the check.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_enable_qos) = true;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_qos_max_db_count) = 0;
  ASSERT_OK(CreatePgsqlNamespace(
      "db6", GetPgsqlNamespaceId(kPgFirstNormalObjectId + 6), &resp));

  // YCQL keyspaces should not be affected by the YSQL limit.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_qos_max_db_count) = 1;
  ASSERT_OK(CreateNamespace("cql_ks", YQLDatabase::YQL_DATABASE_CQL, &resp));
}

} // namespace yb::master
