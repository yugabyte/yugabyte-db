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

#include <regex>
#include <unordered_map>
#include <unordered_set>

#include <glog/stl_logging.h>
#include <gtest/gtest.h>

#include "yb/client/client.h"
#include "yb/client/client-test-util.h"
#include "yb/client/error.h"
#include "yb/client/schema.h"
#include "yb/client/session.h"
#include "yb/client/table_creator.h"
#include "yb/client/table_handle.h"
#include "yb/client/yb_op.h"

#include "yb/dockv/partition.h"
#include "yb/common/ql_type.h"
#include "yb/common/opid.pb.h"
#include "yb/common/schema.h"
#include "yb/common/wire_protocol-test-util.h"
#include "yb/common/wire_protocol.h"

#include "yb/consensus/consensus.messages.h"
#include "yb/consensus/consensus.proxy.h"
#include "yb/consensus/consensus_peers.h"
#include "yb/consensus/consensus_types.pb.h"
#include "yb/consensus/metadata.pb.h"
#include "yb/consensus/opid_util.h"
#include "yb/consensus/quorum_util.h"

#include "yb/dockv/doc_key.h"
#include "yb/dockv/value_type.h"

#include "yb/gutil/map-util.h"
#include "yb/gutil/strings/strcat.h"
#include "yb/gutil/strings/util.h"

#include "yb/integration-tests/cluster_verifier.h"
#include "yb/integration-tests/external_mini_cluster.h"
#include "yb/integration-tests/external_mini_cluster_fs_inspector.h"
#include "yb/integration-tests/test_workload.h"
#include "yb/integration-tests/ts_itest-base.h"

#include "yb/master/master_client.proxy.h"
#include "yb/master/master_cluster.proxy.h"

#include "yb/rpc/messenger.h"
#include "yb/rpc/proxy.h"
#include "yb/rpc/rpc_controller.h"
#include "yb/rpc/rpc_test_util.h"

#include "yb/server/hybrid_clock.h"
#include "yb/server/server_base.proxy.h"

#include "yb/tserver/tserver_admin.proxy.h"
#include "yb/tserver/tserver_service.proxy.h"

#include "yb/util/backoff_waiter.h"
#include "yb/util/format.h"
#include "yb/util/logging.h"
#include "yb/util/oid_generator.h"
#include "yb/util/scope_exit.h"
#include "yb/util/size_literals.h"
#include "yb/util/status_log.h"
#include "yb/util/stopwatch.h"
#include "yb/util/test_thread_holder.h"
#include "yb/util/thread.h"
#include "yb/util/tsan_util.h"
#include "yb/util/flags.h"

using namespace std::literals;

DEFINE_NON_RUNTIME_int32(num_client_threads, 8,
             "Number of client threads to launch");
DEFINE_NON_RUNTIME_int32(client_inserts_per_thread, 50,
             "Number of rows inserted by each client thread");
DEFINE_NON_RUNTIME_int32(client_num_batches_per_thread, 5,
             "In how many batches to group the rows, for each client");
DECLARE_int32(consensus_rpc_timeout_ms);
DECLARE_int32(leader_lease_duration_ms);
DECLARE_int32(ht_lease_duration_ms);
DECLARE_int32(rpc_timeout);

METRIC_DECLARE_entity(server);
METRIC_DECLARE_entity(tablet);
METRIC_DECLARE_counter(not_leader_rejections);
METRIC_DECLARE_gauge_int64(raft_term);
METRIC_DECLARE_counter(raft_concurrent_election_losses);
METRIC_DECLARE_counter(log_cache_disk_reads);
METRIC_DECLARE_gauge_int64(log_cache_num_ops);

namespace yb {
namespace tserver {

using std::unordered_map;
using std::unordered_set;
using std::vector;
using std::shared_ptr;
using std::string;

using client::YBSession;
using consensus::ConsensusServiceProxy;
using consensus::MajoritySize;
using consensus::MakeOpId;
using consensus::PeerMemberType;
using consensus::RaftPeerPB;
using consensus::LeaderLeaseCheckMode;
using itest::AddServer;
using itest::GetReplicaStatusAndCheckIfLeader;
using itest::LeaderStepDown;
using itest::TabletServerMap;
using itest::TabletServerMapUnowned;
using itest::TServerDetails;
using itest::RemoveServer;
using itest::StartElection;
using itest::WaitUntilNumberOfAliveTServersEqual;
using itest::WaitUntilLeader;
using itest::WriteSimpleTestRow;
using master::GetTabletLocationsRequestPB;
using master::GetTabletLocationsResponsePB;
using rpc::RpcController;
using server::SetFlagRequestPB;
using server::SetFlagResponsePB;
using server::HybridClock;
using server::ClockPtr;

static const int kConsensusRpcTimeoutForTests = 50;

static const int kTestRowKey = 1234;
static const int kTestRowIntVal = 5678;

// Observations collected by RunPhantomAckScenario(). See its definition for the sequence.
struct PhantomAckScenarioResult {
  // Status of the client write that only a phantom acknowledgement could have committed.
  Status victim_write_status;

  // Markers (the rows' string_val) whose client write returned success.
  std::vector<std::string> acked_markers;

  // Rows read back from each surviving replica after the kills and the election.
  std::vector<std::string> rows_after_recovery;

  bool Survived(const std::string& marker) const {
    for (const auto& row : rows_after_recovery) {
      if (row.find(marker) != std::string::npos) {
        return true;
      }
    }
    return false;
  }
};

// Integration test for the raft consensus implementation.
// Uses the whole tablet server stack with ExternalMiniCluster.
class RaftConsensusITest : public TabletServerIntegrationTestBase {
 public:
  RaftConsensusITest()
      : inserters_(FLAGS_num_client_threads),
        clock_(new HybridClock()) {
    CHECK_OK(clock_->Init());
  }

  void SetUp() override {
    TabletServerIntegrationTestBase::SetUp();
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_consensus_rpc_timeout_ms) = kConsensusRpcTimeoutForTests;
  }

  void ScanReplica(TabletServerServiceProxy* replica_proxy,
                   vector<string>* results,
                   YBConsistencyLevel consistency_level = YBConsistencyLevel::CONSISTENT_PREFIX) {

    ReadRequestPB req;
    ReadResponsePB resp;
    RpcController rpc;
    rpc.set_timeout(MonoDelta::FromSeconds(10));  // Squelch warnings.

    req.set_tablet_id(tablet_id_);
    req.set_consistency_level(consistency_level);
    auto batch = req.add_ql_batch();
    batch->set_schema_version(0);
    int id = kFirstColumnId;
    auto rsrow = batch->mutable_rsrow_desc();
    for (const auto& col : schema_.columns()) {
      batch->add_selected_exprs()->set_column_id(id);
      batch->mutable_column_refs()->add_ids(id);
      auto coldesc = rsrow->add_rscol_descs();
      coldesc->set_name(col.name());
      col.type()->ToQLTypePB(coldesc->mutable_ql_type());
      ++id;
    }

    // Send the call.
    {
      SCOPED_TRACE(req.DebugString());
      ASSERT_OK(replica_proxy->Read(req, &resp, &rpc));
      SCOPED_TRACE(resp.DebugString());
      if (resp.has_error()) {
        ASSERT_OK(StatusFromPB(resp.error().status()));
      }
    }

    Schema schema(client::MakeColumnSchemasFromColDesc(rsrow->rscol_descs()));
    qlexpr::QLRowBlock result(schema);
    auto data_buffer = ASSERT_RESULT(rpc.ExtractSidecar(0));
    auto data = data_buffer.AsSlice();
    if (!data.empty()) {
      ASSERT_OK(result.Deserialize(QLClient::YQL_CLIENT_CQL, &data));
    }
    for (const auto& row : result.rows()) {
      results->push_back(row.ToString());
    }

    std::sort(results->begin(), results->end());
  }

  // Scan the given replica in a loop until the number of rows
  // is 'expected_count'. If it takes more than 10 seconds, then
  // fails the test.
  void WaitForRowCount(TabletServerServiceProxy* replica_proxy,
                       size_t expected_count,
                       vector<string>* results) {
    LOG(INFO) << "Waiting for row count " << expected_count << "...";
    MonoTime start = MonoTime::Now();
    MonoTime deadline = MonoTime::Now();
    deadline.AddDelta(MonoDelta::FromSeconds(10));
    while (true) {
      results->clear();
      ASSERT_NO_FATALS(ScanReplica(replica_proxy, results));
      if (results->size() == expected_count) {
        LOG(INFO) << "Get rows " << *results;
        return;
      }
      SleepFor(MonoDelta::FromMilliseconds(10));
      if (!MonoTime::Now().ComesBefore(deadline)) {
        break;
      }
    }
    MonoTime end = MonoTime::Now();
    LOG(WARNING) << "Didn't reach row count " << expected_count;
    FAIL() << "Did not reach expected row count " << expected_count
           << " after " << end.GetDeltaSince(start).ToString()
           << ": rows: " << *results;
  }

  // Add an Insert operation to the given consensus request.
  // The row to be inserted is generated based on the OpId.
  void AddOp(const OpId& id, consensus::LWConsensusRequestPB* req);

  string DumpToString(TServerDetails* leader,
                      const vector<string>& leader_results,
                      TServerDetails* replica,
                      const vector<string>& replica_results) {
    string ret = Format("Replica results did not match the leaders."
                        "\nLeader: $0\nReplica: $1. Results size "
                        "L: $2 R: $3",
                        leader->ToString(),
                        replica->ToString(),
                        leader_results.size(),
                        replica_results.size());

    StrAppend(&ret, "Leader Results: \n");
    for (const string& result : leader_results) {
      StrAppend(&ret, result, "\n");
    }

    StrAppend(&ret, "Replica Results: \n");
    for (const string& result : replica_results) {
      StrAppend(&ret, result, "\n");
    }

    return ret;
  }

  void InsertTestRowsRemoteThread(int32_t first_row,
                                  int32_t count,
                                  int num_batches,
                                  const vector<CountDownLatch*>& latches) {
    client::TableHandle table;
    ASSERT_OK(table.Open(kTableName, client_.get()));

    auto session = client_->NewSession(60s);

    for (int i = 0; i < num_batches; i++) {
      SCOPED_TRACE(Format("Batch: $0", i));

      auto first_row_in_batch = first_row + (i * count / num_batches);
      auto last_row_in_batch = first_row_in_batch + count / num_batches;

      for (int j = first_row_in_batch; j < last_row_in_batch; j++) {
        auto op = table.NewWriteOp(session->arena(), QLWriteRequestPB::QL_STMT_INSERT);
        auto* const req = op->mutable_request();
        QLAddInt32HashValue(req, j);
        table.AddInt32ColumnValue(req, "int_val", j * 2);
        table.AddStringColumnValue(req, "string_val", Format("hello $0", j));
        session->Apply(op);
      }

      // We don't handle write idempotency yet. (i.e making sure that when a leader fails
      // writes to it that were eventually committed by the new leader but un-ackd to the
      // client are not retried), so some errors are expected.
      // It's OK as long as the errors are Status::AlreadyPresent();

      int inserted = last_row_in_batch - first_row_in_batch;

      const auto flush_status = session->TEST_FlushAndGetOpsErrors();
      const auto& s = flush_status.status;
      if (PREDICT_FALSE(!s.ok())) {
        for (const auto& e : flush_status.errors) {
          ASSERT_TRUE(e->status().IsAlreadyPresent()) << "Unexpected error: " << e->status();
        }
        inserted -= flush_status.errors.size();
      }

      for (CountDownLatch* latch : latches) {
        latch->CountDown(inserted);
      }
    }

    inserters_.CountDown();
  }

  // Brings Chaos to a MiniTabletServer by introducing random delays. Does this by
  // pausing the daemon a random amount of time.
  void DelayInjectorThread(ExternalTabletServer* tablet_server, int timeout_msec) {
    while (inserters_.count() > 0) {

      // Adjust the value obtained from the normalized gauss. dist. so that we steal the lock
      // longer than the timeout a small (~5%) percentage of the times.
      // (95% corresponds to 1.64485, in a normalized (0,1) gaussian distribution).
      double sleep_time_usec = 1000 *
          ((random_.Normal(0, 1) * timeout_msec) / 1.64485);

      if (sleep_time_usec < 0) sleep_time_usec = 0;

      // Additionally only cause timeouts at all 50% of the time, otherwise sleep.
      double val = (rand() * 1.0) / RAND_MAX;  // NOLINT(runtime/threadsafe_fn)
      if (val < 0.5) {
        SleepFor(MonoDelta::FromMicroseconds(sleep_time_usec));
        continue;
      }

      ASSERT_OK(tablet_server->Pause());
      LOG_IF(INFO, sleep_time_usec > 0.0)
          << "Delay injector thread for TS " << tablet_server->instance_id().permanent_uuid()
          << " SIGSTOPped the ts, sleeping for " << sleep_time_usec << " usec...";
      SleepFor(MonoDelta::FromMicroseconds(sleep_time_usec));
      ASSERT_OK(tablet_server->Resume());
    }
  }

  // Thread which loops until '*finish' becomes true, trying to insert a row
  // on the given tablet server identified by 'replica_idx'.
  void StubbornlyWriteSameRowThread(int replica_idx, const AtomicBool* finish);

  // Starts a cluster whose tservers use the given election timeout jitter, then repeatedly kills
  // the tablet leader under writes and counts the failovers slower than max_failover_time, and the
  // elections the surviving replicas lost to concurrent candidates.
  void CountSlowFailovers(
      double max_jitter_fraction, MonoDelta max_failover_time, int* slow_failovers,
      int64_t* concurrent_election_losses, int delay_vote_ms);

  // Sum of the concurrent-election-loss counters of the given replicas' tservers.
  Result<int64_t> SumConcurrentElectionLosses(const vector<TServerDetails*>& replicas);

  // Stops the current leader of the configuration, runs leader election and then brings it back.
  // Before stopping the leader this pauses all follower nodes in regular intervals so that
  // we get an increased chance of stuff being pending.
  void StopOrKillLeaderAndElectNewOne() {
    bool kill = rand() % 2 == 0;  // NOLINT(runtime/threadsafe_fn)

    TServerDetails* old_leader;
    CHECK_OK(GetLeaderReplicaWithRetries(tablet_id_, &old_leader));
    ExternalTabletServer* old_leader_ets = cluster_->tablet_server_by_uuid(old_leader->uuid());

    vector<TServerDetails*> followers;
    GetOnlyLiveFollowerReplicas(tablet_id_, &followers);

    for (TServerDetails* ts : followers) {
      ExternalTabletServer* ets = cluster_->tablet_server_by_uuid(ts->uuid());
      CHECK_OK(ets->Pause());
      SleepFor(MonoDelta::FromMilliseconds(100));
    }

    // When all are paused also pause or kill the current leader. Since we've waited a bit
    // the old leader is likely to have operations that must be aborted.
    if (kill) {
      old_leader_ets->Shutdown();
    } else {
      CHECK_OK(old_leader_ets->Pause());
    }

    // Resume the replicas.
    for (TServerDetails* ts : followers) {
      ExternalTabletServer* ets = cluster_->tablet_server_by_uuid(ts->uuid());
      CHECK_OK(ets->Resume());
    }

    // Get the new leader.
    TServerDetails* new_leader;
    CHECK_OK(GetLeaderReplicaWithRetries(tablet_id_, &new_leader));

    // Bring the old leader back.
    if (kill) {
      CHECK_OK(old_leader_ets->Restart());
      // Wait until we have the same number of followers.
      auto initial_followers = followers.size();
      do {
        GetOnlyLiveFollowerReplicas(tablet_id_, &followers);
      } while (followers.size() < initial_followers);
    } else {
      CHECK_OK(old_leader_ets->Resume());
    }
  }

  // Writes 'num_writes' operations to the current leader. Each of the operations
  // has a payload of around `size_bytes`. Causes a gtest failure on error.
  void WriteOpsToLeader(int num_writes, size_t size_bytes, bool accept_failure = false);

  // Check for and restart any TS that have crashed.
  // Returns the number of servers restarted.
  int RestartAnyCrashedTabletServers();

  // Assert that no tablet servers have crashed.
  // Tablet servers that have been manually Shutdown() are allowed.
  void AssertNoTabletServersCrashed();

  Result<int64_t> GetNumLogCacheOpsReadFromDisk();

  // Ensure that a majority of servers is required for elections and writes.
  // This is done by pausing a majority and asserting that writes and elections fail,
  // then unpausing the majority and asserting that elections and writes succeed.
  // If fails, throws a gtest assertion.
  // Note: This test assumes all tablet servers listed in tablet_servers are voters.
  void AssertMajorityRequiredForElectionsAndWrites(const TabletServerMapUnowned& tablet_servers,
                                                   const string& leader_uuid);

  // Return the replicas of the specified 'tablet_id', as seen by the Master.
  Status GetTabletLocations(const string& tablet_id, const MonoDelta& timeout,
                            master::TabletLocationsPB* tablet_locations);

  enum WaitForLeader {
    NO_WAIT_FOR_LEADER = 0,
    WAIT_FOR_LEADER = 1
  };

  // Wait for the specified number of replicas to be reported by the master for
  // the given tablet. Fails with an assertion if the timeout expires.
  void WaitForReplicasReportedToMaster(int num_replicas, const string& tablet_id,
                                       const MonoDelta& timeout,
                                       WaitForLeader wait_for_leader,
                                       bool* has_leader,
                                       master::TabletLocationsPB* tablet_locations);

  static const bool WITH_NOTIFICATION_LATENCY = true;
  static const bool WITHOUT_NOTIFICATION_LATENCY = false;
  void DoTestChurnyElections(bool with_latency);

 protected:
  // Flags needed for CauseFollowerToFallBehindLogGC() to work well.
  void AddFlagsForLogRolls(vector<string>* extra_tserver_flags);

  // Pause one of the followers and write enough data to the remaining replicas
  // to cause log GC, then resume the paused follower. On success,
  // 'leader_uuid' will be set to the UUID of the leader, 'orig_term' will be
  // set to the term of the leader before un-pausing the follower, and
  // 'fell_behind_uuid' will be set to the UUID of the follower that was paused
  // and caused to fall behind. These can be used for verification purposes.
  //
  // Certain flags should be set. You can add the required flags with
  // AddFlagsForLogRolls() before starting the cluster.
  void CauseFollowerToFallBehindLogGC(string* leader_uuid,
                                      int64_t* orig_term,
                                      string* fell_behind_uuid);

  void TestAddRemoveServer(PeerMemberType member_type);
  void TestRemoveTserverSucceedsWhenServerInTransition(PeerMemberType member_type);
  void TestRemoveTserverInTransitionSucceeds(PeerMemberType member_type);
  void TestStepDownWhenServerInTransition(PeerMemberType member_type);

  // Drives the phantom-acknowledgement scenario end to end. Defined near the test that uses it,
  // at the bottom of this file.
  void RunPhantomAckScenario(PhantomAckScenarioResult* result);

  std::vector<scoped_refptr<yb::Thread> > threads_;
  CountDownLatch inserters_;
  ClockPtr clock_;
};

void RaftConsensusITest::AddFlagsForLogRolls(vector<string>* extra_tserver_flags) {
  // We configure a small log segment size so that we roll frequently,
  // configure a small cache size so that we evict data from the cache, and
  // retain as few segments as possible. We also turn off async segment
  // allocation -- this ensures that we roll many segments of logs (with async
  // allocation, it's possible that the preallocation is slow and we wouldn't
  // roll deterministically).
  extra_tserver_flags->push_back("--log_cache_size_limit_mb=1");
  extra_tserver_flags->push_back("--log_segment_size_mb=1");
  extra_tserver_flags->push_back("--log_async_preallocate_segments=false");
  extra_tserver_flags->push_back("--log_min_segments_to_retain=1");
  extra_tserver_flags->push_back("--log_min_seconds_to_retain=0");
  // Prevent the flag validator from failing when FLAGS_log_min_seconds_to_retain is also set to 0
  extra_tserver_flags->push_back("--xcluster_checkpoint_max_staleness_secs=0");
  extra_tserver_flags->push_back("--maintenance_manager_polling_interval_ms=100");
  extra_tserver_flags->push_back("--db_write_buffer_size=100000");
  // Retryable request records hold the WAL for the client timeout (60 s) after the workload stops.
  extra_tserver_flags->push_back("--retryable_request_timeout_secs=5");
}

// Test that we can retrieve the permanent uuid of a server running
// consensus service via RPC.
TEST_F(RaftConsensusITest, TestGetPermanentUuid) {
  ASSERT_NO_FATALS(BuildAndStart(vector<string>()));

  TServerDetails* leader = nullptr;
  ASSERT_OK(GetLeaderReplicaWithRetries(tablet_id_, &leader));
  const string expected_uuid = leader->instance_id.permanent_uuid();

  rpc::MessengerBuilder builder("test builder");
  builder.set_num_reactors(1);
  auto messenger = rpc::CreateAutoShutdownMessengerHolder(ASSERT_RESULT(builder.Build()));
  rpc::ProxyCache proxy_cache(messenger.get());

  // Set a decent timeout for allowing the masters to find eachother.
  const auto kTimeout = 30s;
  std::vector<HostPort> endpoints;
  for (const auto& hp : leader->registration->common().private_rpc_addresses()) {
    endpoints.push_back(HostPortFromPB(hp));
  }
  RaftPeerPB peer;
  ASSERT_OK(consensus::SetPermanentUuidForRemotePeer(&proxy_cache, kTimeout, endpoints, &peer));
  ASSERT_EQ(expected_uuid, peer.permanent_uuid());
}

// TODO allow the scan to define an operation id, fetch the last id
// from the leader and then use that id to make the replica wait
// until it is done. This will avoid the sleeps below.
TEST_F(RaftConsensusITest, TestInsertAndMutateThroughConsensus) {
  ASSERT_NO_FATALS(BuildAndStart(vector<string>()));

  int num_iters = AllowSlowTests() ? 10 : 1;

  for (int i = 0; i < num_iters; i++) {
    ASSERT_NO_FATALS(InsertTestRowsRemoteThread(
        i * FLAGS_client_inserts_per_thread,
        FLAGS_client_inserts_per_thread,
        FLAGS_client_num_batches_per_thread,
        vector<CountDownLatch*>()));
  }
  ASSERT_ALL_REPLICAS_AGREE(FLAGS_client_inserts_per_thread * num_iters);
}

TEST_F(RaftConsensusITest, TestFailedOperation) {
  ASSERT_NO_FATALS(BuildAndStart(vector<string>()));

  // Wait until we have a stable leader.
  ASSERT_OK(WaitForServersToAgree(MonoDelta::FromSeconds(10), tablet_servers_,
                                  tablet_id_, 1));

  WriteResponsePB resp;
  RpcController controller;
  controller.set_timeout(MonoDelta::FromSeconds(FLAGS_rpc_timeout));

  TServerDetails* leader = nullptr;
  ASSERT_OK(GetLeaderReplicaWithRetries(tablet_id_, &leader));

  WriteRequestPB req;
  req.set_tablet_id(tablet_id_);
  req.add_ql_write_batch()->set_schema_version(123);

  ASSERT_OK(DCHECK_NOTNULL(leader->tserver_proxy.get())->Write(req, &resp, &controller));
  ASSERT_NE(QLResponsePB::YQL_STATUS_OK, resp.ql_response_batch(0).status())
      << "Response: " << resp.ShortDebugString();

  // Add a proper row so that we can verify that all of the replicas continue
  // to process transactions after a failure. Additionally, this allows us to wait
  // for all of the replicas to finish processing transactions before shutting down,
  // avoiding a potential stall as we currently can't abort transactions (see KUDU-341).

  req.Clear();
  req.set_tablet_id(tablet_id_);
  AddTestRowInsert(0, 0, "original0", &req);

  controller.Reset();
  controller.set_timeout(MonoDelta::FromSeconds(FLAGS_rpc_timeout));

  ASSERT_OK(DCHECK_NOTNULL(leader->tserver_proxy.get())->Write(req, &resp, &controller));
  SCOPED_TRACE(resp.ShortDebugString());
  ASSERT_FALSE(resp.has_error());

  ASSERT_ALL_REPLICAS_AGREE(1);
}

// Inserts rows through consensus and also starts one delay injecting thread
// that steals consensus peer locks for a while. This is meant to test that
// even with timeouts and repeated requests consensus still works.
TEST_F(RaftConsensusITest, MultiThreadedMutateAndInsertThroughConsensus) {
  ASSERT_NO_FATALS(BuildAndStart(vector<string>()));

  if (500 == FLAGS_client_inserts_per_thread) {
    if (AllowSlowTests()) {
      ANNOTATE_UNPROTECTED_WRITE(FLAGS_client_inserts_per_thread) =
          FLAGS_client_inserts_per_thread * 10;
      ANNOTATE_UNPROTECTED_WRITE(FLAGS_client_num_batches_per_thread) =
          FLAGS_client_num_batches_per_thread * 10;
    }
  }

  int num_threads = FLAGS_num_client_threads;
  for (int i = 0; i < num_threads; i++) {
    scoped_refptr<yb::Thread> new_thread;
    CHECK_OK(yb::Thread::Create("test", Format("ts-test$0", i),
                                  &RaftConsensusITest::InsertTestRowsRemoteThread,
                                  this, i * FLAGS_client_inserts_per_thread,
                                  FLAGS_client_inserts_per_thread,
                                  FLAGS_client_num_batches_per_thread,
                                  vector<CountDownLatch*>(),
                                  &new_thread));
    threads_.push_back(new_thread);
  }
  for (int i = 0; i < FLAGS_num_replicas; i++) {
    scoped_refptr<yb::Thread> new_thread;
    CHECK_OK(yb::Thread::Create("test", Format("chaos-test$0", i),
                                  &RaftConsensusITest::DelayInjectorThread,
                                  this, cluster_->tablet_server(i),
                                  kConsensusRpcTimeoutForTests,
                                  &new_thread));
    threads_.push_back(new_thread);
  }
  for (scoped_refptr<yb::Thread> thr : threads_) {
    CHECK_OK(ThreadJoiner(thr.get()).Join());
  }

  ASSERT_ALL_REPLICAS_AGREE(FLAGS_client_inserts_per_thread * FLAGS_num_client_threads);
}

TEST_F(RaftConsensusITest, TestReadOnNonLeader) {
  ASSERT_NO_FATALS(BuildAndStart(vector<string>()));

  // Wait for the initial leader election to complete.
  ASSERT_OK(WaitForServersToAgree(MonoDelta::FromSeconds(10), tablet_servers_,
                                  tablet_id_, 1));

  // By default reads should be allowed only on the leader.
  ReadRequestPB req;
  ReadResponsePB resp;
  RpcController rpc;
  req.set_tablet_id(tablet_id_);

  // Perform a read on one of the followers.
  vector<TServerDetails*> followers;
  GetOnlyLiveFollowerReplicas(tablet_id_, &followers);

  for (const auto& follower : followers) {
    rpc.Reset();
    ASSERT_OK(follower->tserver_proxy->Read(req, &resp, &rpc));
    ASSERT_TRUE(resp.has_error());
    ASSERT_EQ(TabletServerErrorPB_Code_NOT_THE_LEADER, resp.error().code());
  }
}

TEST_F(RaftConsensusITest, TestInsertOnNonLeader) {
  ASSERT_NO_FATALS(BuildAndStart(vector<string>()));

  // Wait for the initial leader election to complete.
  ASSERT_OK(WaitForServersToAgree(MonoDelta::FromSeconds(10), tablet_servers_,
                                  tablet_id_, 1));

  // Manually construct a write RPC to a replica and make sure it responds
  // with the correct error code.
  WriteRequestPB req;
  WriteResponsePB resp;
  RpcController rpc;
  req.set_tablet_id(tablet_id_);
  AddTestRowInsert(kTestRowKey, kTestRowIntVal, "hello world via RPC", &req);

  // Get the leader.
  vector<TServerDetails*> followers;
  GetOnlyLiveFollowerReplicas(tablet_id_, &followers);

  ASSERT_OK(followers[0]->tserver_proxy->Write(req, &resp, &rpc));
  SCOPED_TRACE(resp.DebugString());
  ASSERT_TRUE(resp.has_error());
  Status s = StatusFromPB(resp.error().status());
  EXPECT_TRUE(s.IsIllegalState());
  ASSERT_STR_CONTAINS(s.message().ToBuffer(), "Not the leader");
  // TODO: need to change the error code to be something like REPLICA_NOT_LEADER
  // so that the client can properly handle this case! plumbing this is a little difficult
  // so not addressing at the moment.
  ASSERT_ALL_REPLICAS_AGREE(0);
}

TEST_F(RaftConsensusITest, TestRunLeaderElection) {
  // Reset consensus rpc timeout to the default value or the election might fail often.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_consensus_rpc_timeout_ms) = 1000;

  ASSERT_NO_FATALS(BuildAndStart(vector<string>()));

  int num_iters = AllowSlowTests() ? 10 : 1;

  ASSERT_NO_FATALS(InsertTestRowsRemoteThread(
      0,
      FLAGS_client_inserts_per_thread * num_iters,
      FLAGS_client_num_batches_per_thread,
      vector<CountDownLatch*>()));

  ASSERT_ALL_REPLICAS_AGREE(FLAGS_client_inserts_per_thread * num_iters);

  // Select the last follower to be new leader.
  vector<TServerDetails*> followers;
  GetOnlyLiveFollowerReplicas(tablet_id_, &followers);

  // Now shutdown the current leader.
  TServerDetails* leader = DCHECK_NOTNULL(GetLeaderReplicaOrNull(tablet_id_));
  ExternalTabletServer* leader_ets = cluster_->tablet_server_by_uuid(leader->uuid());
  leader_ets->Shutdown();

  TServerDetails* replica = followers.back();
  CHECK_NE(leader->instance_id.permanent_uuid(), replica->instance_id.permanent_uuid());

  // Make the new replica leader.
  ASSERT_OK(StartElection(replica, tablet_id_, MonoDelta::FromSeconds(10)));

  // Insert a bunch more rows.
  ASSERT_NO_FATALS(InsertTestRowsRemoteThread(
      FLAGS_client_inserts_per_thread * num_iters,
      FLAGS_client_inserts_per_thread * num_iters,
      FLAGS_client_num_batches_per_thread,
      vector<CountDownLatch*>()));

  // Restart the original replica and make sure they all agree.
  ASSERT_OK(leader_ets->Restart());

  ASSERT_ALL_REPLICAS_AGREE(FLAGS_client_inserts_per_thread * num_iters * 2);
}

void RaftConsensusITest::WriteOpsToLeader(int num_writes, size_t size_bytes, bool accept_failure) {
  TServerDetails* leader = nullptr;
  ASSERT_OK(GetLeaderReplicaWithRetries(tablet_id_, &leader));

  WriteRequestPB req;
  WriteResponsePB resp;
  RpcController rpc;
  rpc.set_timeout(MonoDelta::FromMilliseconds(10000));
  int key = 0;

  // generate dummy payload.
  string test_payload(size_bytes, '0');
  for (int i = 0; i < num_writes; i++) {
    req.Clear();
    req.set_tablet_id(tablet_id_);
    AddTestRowInsert(key, key, test_payload, &req);
    key++;

    if (accept_failure) {
      rpc.Reset();
      WARN_NOT_OK(leader->tserver_proxy->Write(req, &resp, &rpc), "Write failed");
      continue;
    }
    // Leader lookup waits only for the old leader lease. A new leader rejects writes until the
    // old leader's hybrid time lease expires too, which can be slightly later. Retry like
    // YBClient does.
    auto wait_status = WaitFor([&]() -> Result<bool> {
      rpc.Reset();
      resp.Clear();
      RETURN_NOT_OK(leader->tserver_proxy->Write(req, &resp, &rpc));
      return !resp.has_error() || resp.error().status().code() != AppStatusPB::LEADER_HAS_NO_LEASE;
    }, 10s * kTimeMultiplier, "Write accepted by leader");
    ASSERT_FALSE(resp.has_error()) << resp.ShortDebugString();
    ASSERT_OK(wait_status);
  }
}

// Test that when a follower is stopped for a long time, the log cache
// properly evicts operations, but still allows the follower to catch
// up when it comes back.
TEST_F(RaftConsensusITest, TestCatchupAfterOpsEvicted) {
  vector<string> extra_flags;
  extra_flags.push_back("--log_cache_size_limit_mb=1");
  extra_flags.push_back("--rpc_throttle_threshold_bytes=-1");
  extra_flags.push_back("--consensus_max_batch_size_bytes=500000");
  ASSERT_NO_FATALS(BuildAndStart(extra_flags));
  TServerDetails* replica = (*tablet_replicas_.begin()).second;
  ASSERT_TRUE(replica != nullptr);
  ExternalTabletServer* replica_ets = cluster_->tablet_server_by_uuid(replica->uuid());

  // Pause a replica.
  ASSERT_OK(replica_ets->Pause());
  LOG(INFO)<< "Paused one of the replicas, starting to write.";

  // Insert 3MB worth of data.
  const int kNumWrites = 25;
  ASSERT_NO_FATALS(WriteOpsToLeader(kNumWrites, 128_KB));

  // Now unpause the replica, the lagging replica should eventually catch back up.
  ASSERT_OK(replica_ets->Resume());

  ASSERT_ALL_REPLICAS_AGREE(kNumWrites);
}

Result<int64_t> RaftConsensusITest::GetNumLogCacheOpsReadFromDisk() {
  TServerDetails* leader = nullptr;
  RETURN_NOT_OK(GetLeaderReplicaWithRetries(tablet_id_, &leader));
  return cluster_->tablet_server_by_uuid(leader->uuid())->GetMetric<int64>(
      &METRIC_ENTITY_tablet,
      nullptr,
      &METRIC_log_cache_disk_reads,
      "value");
}

// Test that when a follower is stopped for a long time, the log cache
// reads few ops from disk due to exponential backoff on number of ops
// to replicate to an unresponsive follower.
TEST_F(RaftConsensusITest, TestCatchupOpsReadFromDisk) {
  vector<string> extra_flags = {
      "--log_cache_size_limit_mb=1"s,
      "--enable_consensus_exponential_backoff=true"s
  };
  ASSERT_NO_FATALS(BuildAndStart(extra_flags));
  TServerDetails* replica = tablet_replicas_.begin()->second;
  ASSERT_TRUE(replica != nullptr);
  ExternalTabletServer* replica_ets = cluster_->tablet_server_by_uuid(replica->uuid());

  // Pause a replica.
  ASSERT_OK(replica_ets->Pause());
  LOG(INFO) << "Paused replica " << replica->uuid() << ", starting to write.";

  // Insert 3MB worth of data.
  const int kNumWrites = 1000;
  ASSERT_NO_FATALS(WriteOpsToLeader(kNumWrites, 3_KB));

  // Allow for unsuccessful replication attempts to lagging follower.
  SleepFor(5s);

  // Confirm that in the steady state the leader is not reading any new ops from disk since it has
  // reached 0 and is sending only NOOP.
  auto ops_before = ASSERT_RESULT(GetNumLogCacheOpsReadFromDisk());
  SleepFor(10s);
  auto ops_after = ASSERT_RESULT(GetNumLogCacheOpsReadFromDisk());
  EXPECT_EQ(ops_before, ops_after);

  // Now unpause the replica, the lagging replica should eventually catch back up.
  ASSERT_OK(replica_ets->Resume());

  // Wait for successful replication to resumed follower.
  ASSERT_OK(WaitForServersToAgree(30s, tablet_servers_, tablet_id_,
                                  kNumWrites));

  auto final_ops_read_from_disk = ASSERT_RESULT(GetNumLogCacheOpsReadFromDisk());
  LOG(INFO)<< "Ops read from disk: " << final_ops_read_from_disk;

  // NOTE: empirically determined threshold.
  const int kOpsReadFromDiskThreshold = kNumWrites * 2;
  ASSERT_LE(final_ops_read_from_disk, kOpsReadFromDiskThreshold);
}

// Test that when a follower is paused so that it misses several writes, is resumed
// briefly such that it only receives some of the entries from the leader but
// becomes aware of the highest committed op id, it is able to bootstrap successfully
// after a restart.
TEST_F(RaftConsensusITest, TestLaggingFollowerRestart) {
  vector<string> extra_flags = {
      "--consensus_inject_latency_ms_in_notifications=10"s,
      "--rpc_throttle_threshold_bytes=-1"s,
      "--consensus_max_batch_size_bytes=512"s
  };
  ASSERT_NO_FATALS(BuildAndStart(extra_flags));

  // Find leader.
  TServerDetails* leader = nullptr;
  ASSERT_OK(FindTabletLeader(tablet_servers_, tablet_id_, 30s, &leader));
  CHECK_NOTNULL(leader);

  // Find a follower to pause, resume, and restart.
  TServerDetails* replica = nullptr;
  for (const auto& tablet_replica : tablet_replicas_) {
      TServerDetails* ts_details = tablet_replica.second;
      if (ts_details->uuid() != leader->uuid()) {
        replica = ts_details;
        break;
      }
  }
  CHECK_NOTNULL(replica);
  ASSERT_NE(replica->uuid(), leader->uuid());

  ExternalTabletServer* replica_ets = cluster_->tablet_server_by_uuid(replica->uuid());

  // Pause a replica.
  ASSERT_OK(replica_ets->Pause());
  LOG(INFO)<< "Paused replica " << replica->uuid() << ", starting to write.";

  // Insert 3MB worth of data.
  const int kNumWrites = 1000;
  ASSERT_NO_FATALS(WriteOpsToLeader(kNumWrites, 3_KB));

  // Allow for paused replica to lag.
  SleepFor(20s);

  // Now unpause the replica, the lagging replica should eventually catch back up.
  ASSERT_OK(replica_ets->Resume());
  LOG(INFO)<< "Resumed replica " << replica->uuid() << ".";

  // Wait for resumed follower to get some but not all entries.
  int64_t actual_minimum_index = consensus::kInvalidOpIdIndex;
  ASSERT_OK(WaitUntilAllReplicasHaveOp(kNumWrites / 4, tablet_id_,
                                       TServerDetailsVector(tablet_servers_), 10s,
                                       &actual_minimum_index));
  LOG(INFO) << "Replica " << replica->uuid() << " received " << actual_minimum_index;
  ASSERT_LT(actual_minimum_index, kNumWrites);

  replica_ets->Shutdown();
  LOG(INFO)<< "Shutdown replica " << replica->uuid() << ".";

  CHECK_OK(replica_ets->Restart());
  LOG(INFO)<< "Restarted replica " << replica->uuid() << ".";

  // Wait for successful replication to restarted follower.
  ASSERT_OK(WaitForServersToAgree(60s, tablet_servers_, tablet_id_, kNumWrites));
}

// Test that when a follower is shutdown so that it misses several writes, the
// leader evicts almost all entries from log cache.
TEST_F(RaftConsensusITest, TestLaggingFollowerLogCacheEviction) {
  const auto kHeartBeatInterval = 1s;
  const int32_t kConsensusLaggingFollowerThreshold = 10;

  vector<string> extra_flags = {
      "--consensus_inject_latency_ms_in_notifications=10"s,
      "--rpc_throttle_threshold_bytes=-1"s,
      "--consensus_max_batch_size_bytes=1024"s,
      Format("--consensus_lagging_follower_threshold=$0", kConsensusLaggingFollowerThreshold),
      Format("--raft_heartbeat_interval_ms=$0", ToMilliseconds(kHeartBeatInterval))
  };
  ASSERT_NO_FATALS(BuildAndStart(extra_flags));

  // Find leader.
  TServerDetails* leader = nullptr;
  ASSERT_OK(FindTabletLeader(tablet_servers_, tablet_id_, 30s, &leader));
  CHECK_NOTNULL(leader);

  // Find a follower to pause, resume, and restart.
  TServerDetails* replica = nullptr;
  for (const auto& tablet_replica : tablet_replicas_) {
    TServerDetails* ts_details = tablet_replica.second;
    if (ts_details->uuid() != leader->uuid()) {
      replica = ts_details;
      break;
    }
  }
  CHECK_NOTNULL(replica);
  ASSERT_NE(replica->uuid(), leader->uuid());

  ExternalTabletServer* replica_ets = cluster_->tablet_server_by_uuid(replica->uuid());

  // Shutdown a replica.
  replica_ets->Shutdown();
  LOG(INFO)<< "Shutdown replica " << replica->uuid() << ".";

  // Insert 3MB worth of data.
  const int kNumWrites = 1000;
  ASSERT_NO_FATALS(WriteOpsToLeader(kNumWrites, 3_KB));

  // Allow for shutdown replica to be retransmitted to more than
  // consensus_lagging_follower_threshold times so that it can be marked as lagging.
  // Also use a multiplicative factor to reduce flakiness.
  SleepFor(kHeartBeatInterval * kConsensusLaggingFollowerThreshold * 2);

  // Allow for shutdown replica to lag.
  auto active_tablet_servers = CreateTabletServerMapUnowned(tablet_servers_);
  ASSERT_EQ(1, active_tablet_servers.erase(replica->uuid()));
  ASSERT_OK(WaitForServersToAgree(60s, active_tablet_servers, tablet_id_, kNumWrites));

  // Find log cache num ops at leader - value from non-leaders will be zero,
  // hence it is unncessary to omit values from followers.
  int64_t log_cache_num_ops = 0;
  for (const auto& tablet_replica : tablet_replicas_) {
    // Skip shutdown replica.
    if (tablet_replica.second->uuid() == replica->uuid()) {
      continue;
    }

    log_cache_num_ops += ASSERT_RESULT(
        cluster_->tablet_server_by_uuid(tablet_replica.second->uuid())->GetMetric<int64>(
            &METRIC_ENTITY_tablet,
            nullptr,
            &METRIC_log_cache_num_ops,
            "value"));
  }
  LOG(INFO)<< "Num ops in log cache: " << log_cache_num_ops;

  // NOTE: empirically determined threshold.
  const int kLogCacheNumOpsThreshold = kNumWrites / 10;
  ASSERT_LE(log_cache_num_ops, kLogCacheNumOpsThreshold);

  // Now restart the replica shutdown earlier, the lagging replica should eventually catch back up.
  CHECK_OK(replica_ets->Restart());
  LOG(INFO)<< "Restarted replica " << replica->uuid() << ".";

  // Wait for successful replication to restarted follower.
  ASSERT_OK(WaitForServersToAgree(60s, tablet_servers_, tablet_id_, kNumWrites));
}

TEST_F(RaftConsensusITest, TestAddRemoveNonVoter) {
  MonoDelta kTimeout = MonoDelta::FromSeconds(30);
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_num_tablet_servers) = 3;
  vector<string> ts_flags = {
    "--enable_leader_failure_detection=false"s,
    "--TEST_delay_end_rbs_session_ms=1000"s,
    "--follower_unavailable_considered_failed_sec=6"s,
  };
  vector<string> master_flags = {
    "--catalog_manager_wait_for_new_tablets_to_elect_leader=false"s,
    "--use_create_table_leader_hint=false"s,
  };
  ASSERT_NO_FATALS(BuildAndStart(ts_flags, master_flags));

  vector<TServerDetails*> tservers = TServerDetailsVector(tablet_servers_);
  ASSERT_EQ(FLAGS_num_tablet_servers, tservers.size());

  // Elect server 0 as leader and wait for log index 1 to propagate to all servers.
  TServerDetails* leader_tserver = tservers[0];
  const string& leader_uuid = tservers[0]->uuid();
  ASSERT_OK(StartElection(leader_tserver, tablet_id_, kTimeout));
  int64_t min_index = 1;
  ASSERT_OK(WaitForServersToAgree(kTimeout, tablet_servers_, tablet_id_, min_index, &min_index));
  ASSERT_OK(WaitUntilCommittedOpIdIndexIsAtLeast(&min_index, leader_tserver, tablet_id_, kTimeout));

  // Kill the master, so we can change the config without interference.
  cluster_->master()->Shutdown();

  auto active_tablet_servers = CreateTabletServerMapUnowned(tablet_servers_);

  // Do majority correctness check for 3 servers.
  ASSERT_NO_FATALS(AssertMajorityRequiredForElectionsAndWrites(active_tablet_servers, leader_uuid));
  auto cur_log_index = ASSERT_RESULT(GetLastOpIdForReplica(
      tablet_id_, leader_tserver, consensus::RECEIVED_OPID, kTimeout)).index;

  // Remove tablet server 2, so we can add it as an observer.
  vector<int> remove_list = { 2, 1 };
  LOG(INFO) << "Remove: Going from 3 voter replicas to 2 voter replicas";

  TServerDetails* tserver_to_remove = tservers[2];
  LOG(INFO) << "Removing tserver with uuid " << tserver_to_remove->uuid();
  ASSERT_OK(RemoveServer(leader_tserver, tablet_id_, tserver_to_remove, std::nullopt, kTimeout));
  ASSERT_EQ(1, active_tablet_servers.erase(tserver_to_remove->uuid()));
  ASSERT_OK(WaitForServersToAgree(kTimeout, active_tablet_servers, tablet_id_, ++cur_log_index));

  // Do majority correctness check for each incremental decrease.
  ASSERT_NO_FATALS(AssertMajorityRequiredForElectionsAndWrites(active_tablet_servers, leader_uuid));
  cur_log_index = ASSERT_RESULT(GetLastOpIdForReplica(
      tablet_id_, leader_tserver, consensus::RECEIVED_OPID, kTimeout)).index;

  // Add the tablet server back as an observer.
  LOG(INFO) << "Add: Creating a new read replica";

  TServerDetails* tserver_to_add = tservers[2];
  LOG(INFO) << "Adding tserver with uuid " << tserver_to_add->uuid();

  ASSERT_OK(DeleteTablet(
      tserver_to_add, tablet_id_, tablet::TABLET_DATA_TOMBSTONED, std::nullopt, kTimeout));

  ASSERT_OK(AddServer(
      leader_tserver, tablet_id_, tserver_to_add, PeerMemberType::PRE_OBSERVER, std::nullopt,
      kTimeout));

  consensus::ConsensusStatePB cstate;
  ASSERT_OK(itest::GetConsensusState(
      leader_tserver, tablet_id_, consensus::CONSENSUS_CONFIG_COMMITTED, kTimeout, &cstate));

  // Verify that this tserver member type was set correctly.
  for (const auto& peer : cstate.config().peers()) {
    if (peer.permanent_uuid() == tserver_to_add->uuid()) {
      ASSERT_EQ(PeerMemberType::PRE_OBSERVER, peer.member_type());
    }
  }

  // Wait until the ChangeConfig has finished and this tserver has been made a VOTER.
  ASSERT_OK(WaitUntilCommittedConfigNumVotersIs(active_tablet_servers.size(), leader_tserver,
                                                tablet_id_, MonoDelta::FromSeconds(10)));
  ASSERT_OK(WaitUntilCommittedConfigMemberTypeIs(1, leader_tserver, tablet_id_,
                                                 MonoDelta::FromSeconds(10),
                                                 PeerMemberType::OBSERVER));

  ASSERT_OK(WaitForServersToAgree(kTimeout, active_tablet_servers, tablet_id_, ++cur_log_index));

  // Pause the read replica and assert that it gets removed from the configuration.
  ASSERT_OK(cluster_->tablet_server_by_uuid(tserver_to_add->uuid())->Pause());
  ASSERT_OK(WaitUntilCommittedConfigMemberTypeIs(0, leader_tserver, tablet_id_,
                                                 MonoDelta::FromSeconds(20),
                                                 PeerMemberType::OBSERVER));
}

void RaftConsensusITest::CauseFollowerToFallBehindLogGC(string* leader_uuid,
                                                        int64_t* orig_term,
                                                        string* fell_behind_uuid) {
  MonoDelta kTimeout = MonoDelta::FromSeconds(10);
  // Wait for all of the replicas to have acknowledged the elected
  // leader and logged the first NO_OP.
  ASSERT_OK(WaitForServersToAgree(kTimeout, tablet_servers_, tablet_id_, 1));

  // Pause one server. This might be the leader, but pausing it will cause
  // a leader election to happen.
  TServerDetails* replica = (*tablet_replicas_.begin()).second;
  ExternalTabletServer* replica_ets = cluster_->tablet_server_by_uuid(replica->uuid());
  ASSERT_OK(replica_ets->Pause());

  // Find a leader. In case we paused the leader above, this will wait until
  // we have elected a new one.
  TServerDetails* leader = nullptr;
  while (true) {
    Status s = GetLeaderReplicaWithRetries(tablet_id_, &leader);
    if (s.ok() && leader != nullptr && leader != replica) {
      break;
    }
    SleepFor(MonoDelta::FromMilliseconds(10));
  }
  *leader_uuid = leader->uuid();
  int leader_index = cluster_->tablet_server_index_by_uuid(*leader_uuid);

  TestYcqlWorkload workload(cluster_.get());
  workload.set_table_name(kTableName);
  workload.set_timeout_allowed(true);
  workload.set_payload_bytes(128 * 1024);  // Write ops of size 128KB.
  workload.set_write_batch_size(1);
  workload.set_num_write_threads(4);
  workload.Setup();
  workload.Start();

  LOG(INFO) << "Waiting until we've written at least 4MB...";
  while (workload.rows_inserted() < 8 * 4) {
    SleepFor(MonoDelta::FromMilliseconds(10));
  }
  workload.StopAndJoin();

  LOG(INFO) << "Waiting for log GC on " << leader->uuid();
  // Some WAL segments must exist, but wal segment 1 must not exist.

  ASSERT_OK(inspect_->WaitForFilePatternInTabletWalDirOnTs(
      leader_index, tablet_id_, { "wal-" }, { "wal-000000001" }));

  LOG(INFO) << "Log GC complete on " << leader->uuid();

  // Then wait another couple of seconds to be sure that it has bothered to try
  // to write to the paused peer.
  // TODO: would be nice to be able to poll the leader with an RPC like
  // GetLeaderStatus() which could tell us whether it has made any requests
  // since the log GC.
  SleepFor(MonoDelta::FromSeconds(2));

  // Make a note of whatever the current term of the cluster is,
  // before we resume the follower.
  {
    OpId op_id = ASSERT_RESULT(GetLastOpIdForReplica(
        tablet_id_, leader, consensus::RECEIVED_OPID, kTimeout));
    *orig_term = op_id.term;
    LOG(INFO) << "Servers converged with original term " << *orig_term;
  }

  // Resume the follower.
  LOG(INFO) << "Resuming " << replica->uuid();
  ASSERT_OK(replica_ets->Resume());

  // Ensure that none of the tablet servers crashed.
  for (size_t i = 0; i < cluster_->num_tablet_servers(); i++) {
    // Make sure it didn't crash.
    ASSERT_TRUE(cluster_->tablet_server(i)->IsProcessAlive())
      << "Tablet server " << i << " crashed";
  }
  *fell_behind_uuid = replica->uuid();
}

void RaftConsensusITest::TestAddRemoveServer(PeerMemberType member_type) {
  ASSERT_TRUE(member_type == PeerMemberType::PRE_VOTER ||
              member_type == PeerMemberType::PRE_OBSERVER);

  MonoDelta kTimeout = MonoDelta::FromSeconds(30);
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_num_tablet_servers) = 3;
  vector<string> ts_flags = {
    "--enable_leader_failure_detection=false"s,
    "--TEST_delay_end_rbs_session_ms=1000"s,
  };
  vector<string> master_flags = {
    "--catalog_manager_wait_for_new_tablets_to_elect_leader=false"s,
    "--use_create_table_leader_hint=false"s,
  };
  ASSERT_NO_FATALS(BuildAndStart(ts_flags, master_flags));

  vector<TServerDetails*> tservers = TServerDetailsVector(tablet_servers_);
  ASSERT_EQ(FLAGS_num_tablet_servers, tservers.size());

  // Elect server 0 as leader and wait for log index 1 to propagate to all servers.
  TServerDetails* leader_tserver = tservers[0];
  const string& leader_uuid = tservers[0]->uuid();
  ASSERT_OK(StartElection(leader_tserver, tablet_id_, kTimeout));
  ASSERT_OK(WaitForServersToAgree(kTimeout, tablet_servers_, tablet_id_, 1));
  ASSERT_OK(WaitUntilCommittedOpIdIndexIs(1, leader_tserver, tablet_id_, kTimeout));

  // Make sure the server rejects removal of itself from the configuration.
  Status s = RemoveServer(
      leader_tserver, tablet_id_, leader_tserver, std::nullopt, kTimeout, NULL, false /* retry */);
  ASSERT_TRUE(s.IsInvalidArgument())
      << "Should not be able to remove self from config: " << s.ToString();

  // Insert the row that we will update throughout the test.
  ASSERT_OK(WriteSimpleTestRow(
      leader_tserver, tablet_id_, kTestRowKey, kTestRowIntVal, "initial insert", kTimeout));

  // Kill the master, so we can change the config without interference.
  cluster_->master()->Shutdown();

  auto active_tablet_servers = CreateTabletServerMapUnowned(tablet_servers_);

  // Do majority correctness check for 3 servers.
  ASSERT_NO_FATALS(AssertMajorityRequiredForElectionsAndWrites(active_tablet_servers, leader_uuid));
  int64_t cur_log_index = ASSERT_RESULT(GetLastOpIdForReplica(
      tablet_id_, leader_tserver, consensus::RECEIVED_OPID, kTimeout)).index;

  // Go from 3 tablet servers down to 1 in the configuration.
  vector<int> remove_list = { 2, 1 };
  for (int to_remove_idx : remove_list) {
    auto num_servers = active_tablet_servers.size();
    LOG(INFO) << "Remove: Going from " << num_servers << " to " << num_servers - 1 << " replicas";

    TServerDetails* tserver_to_remove = tservers[to_remove_idx];
    LOG(INFO) << "Removing tserver with uuid " << tserver_to_remove->uuid();
    ASSERT_OK(RemoveServer(leader_tserver, tablet_id_, tserver_to_remove, std::nullopt, kTimeout));
    ASSERT_EQ(1, active_tablet_servers.erase(tserver_to_remove->uuid()));
    ASSERT_OK(WaitForServersToAgree(kTimeout, active_tablet_servers, tablet_id_, ++cur_log_index));

    // Do majority correctness check for each incremental decrease.
    ASSERT_NO_FATALS(AssertMajorityRequiredForElectionsAndWrites(
        active_tablet_servers, leader_uuid));
    cur_log_index = ASSERT_RESULT(GetLastOpIdForReplica(
        tablet_id_, leader_tserver, consensus::RECEIVED_OPID, kTimeout)).index;
  }

  int num_observers = 0;
  // Add the tablet servers back, in reverse order, going from 1 to 3 servers in the configuration.
  vector<int> add_list = { 1, 2 };
  for (int to_add_idx : add_list) {
    auto num_servers = active_tablet_servers.size();
    if (PeerMemberType::PRE_VOTER == member_type) {
      LOG(INFO) << "Add: Going from " << num_servers << " to " << num_servers + 1 << " replicas";
    } else {
      LOG(INFO) << "Add: Going from " << num_observers<< " to " << num_observers + 1
                << " observers";
    }

    TServerDetails* tserver_to_add = tservers[to_add_idx];
    LOG(INFO) << "Adding tserver with uuid " << tserver_to_add->uuid();

    ASSERT_OK(DeleteTablet(
        tserver_to_add, tablet_id_, tablet::TABLET_DATA_TOMBSTONED, std::nullopt, kTimeout));

    ASSERT_OK(
        AddServer(leader_tserver, tablet_id_, tserver_to_add, member_type, std::nullopt, kTimeout));

    consensus::ConsensusStatePB cstate;
    ASSERT_OK(itest::GetConsensusState(leader_tserver, tablet_id_,
                                       consensus::CONSENSUS_CONFIG_COMMITTED, kTimeout, &cstate));

    // Verify that this tserver member type was set correctly.
    for (const auto& peer : cstate.config().peers()) {
      if (peer.permanent_uuid() == tserver_to_add->uuid()) {
        ASSERT_EQ(member_type, peer.member_type());
        LOG(INFO) << "tserver with uuid " << tserver_to_add->uuid() << " was added as a "
                  << PeerMemberType_Name(peer.member_type());
      }
    }

    if (PeerMemberType::PRE_VOTER == member_type) {
      InsertOrDie(&active_tablet_servers, tserver_to_add->uuid(), tserver_to_add);
    } else {
      num_observers++;
    }

    // Wait until the ChangeConfig has finished and this tserver has been made a VOTER.
    ASSERT_OK(WaitUntilCommittedConfigNumVotersIs(active_tablet_servers.size(), leader_tserver,
                                                    tablet_id_, MonoDelta::FromSeconds(10)));
    ASSERT_OK(WaitUntilCommittedConfigMemberTypeIs(num_observers, leader_tserver, tablet_id_,
                                                   MonoDelta::FromSeconds(10),
                                                   PeerMemberType::OBSERVER));

    ASSERT_OK(WaitForServersToAgree(kTimeout, active_tablet_servers, tablet_id_, ++cur_log_index));

    // Do majority correctness check for each incremental increase.
    ASSERT_NO_FATALS(AssertMajorityRequiredForElectionsAndWrites(
        active_tablet_servers, leader_uuid));
    cur_log_index = ASSERT_RESULT(GetLastOpIdForReplica(
        tablet_id_, leader_tserver, consensus::RECEIVED_OPID, kTimeout)).index;
  }
}

void RaftConsensusITest::TestRemoveTserverSucceedsWhenServerInTransition(
    PeerMemberType member_type) {
  ASSERT_TRUE(member_type == PeerMemberType::PRE_VOTER ||
              member_type == PeerMemberType::PRE_OBSERVER);

  ANNOTATE_UNPROTECTED_WRITE(FLAGS_num_tablet_servers) = 3;
  vector<string> ts_flags = {
    "--enable_leader_failure_detection=false"s,
    "--TEST_delay_end_rbs_session_ms=10000"s,
  };
  vector<string> master_flags = {
    "--catalog_manager_wait_for_new_tablets_to_elect_leader=false",
    "--use_create_table_leader_hint=false"s,
  };
  ASSERT_NO_FATALS(BuildAndStart(ts_flags, master_flags));

  vector<TServerDetails*> tservers = TServerDetailsVector(tablet_servers_);
  ASSERT_EQ(FLAGS_num_tablet_servers, tservers.size());

  // Elect server 0 as leader and wait for log index 1 to propagate to all servers.
  TServerDetails* initial_leader = tservers[0];
  const MonoDelta timeout = MonoDelta::FromSeconds(10);
  ASSERT_OK(StartElection(initial_leader, tablet_id_, timeout));
  ASSERT_OK(WaitForServersToAgree(timeout, tablet_servers_, tablet_id_, 1));
  ASSERT_OK(WaitUntilCommittedOpIdIndexIs(1, initial_leader, tablet_id_, timeout));

  // The server we will remove and then bring back.
  TServerDetails* tserver = tservers[2];

  // Kill the master, so we can change the config without interference.
  cluster_->master()->Shutdown();

  // Now remove server 2 from the configuration.
  auto active_tablet_servers = CreateTabletServerMapUnowned(tablet_servers_);
  LOG(INFO) << "Removing tserver with uuid " << tserver->uuid();
  ASSERT_OK(
      RemoveServer(initial_leader, tablet_id_, tserver, std::nullopt, MonoDelta::FromSeconds(10)));
  ASSERT_EQ(1, active_tablet_servers.erase(tserver->uuid()));
  int64_t cur_log_index = 2;
  ASSERT_OK(WaitForServersToAgree(
      MonoDelta::FromSeconds(10), active_tablet_servers, tablet_id_, cur_log_index));
  ASSERT_OK(WaitUntilCommittedOpIdIndexIs(cur_log_index, initial_leader, tablet_id_, timeout));

  ASSERT_OK(DeleteTablet(
      tserver, tablet_id_, tablet::TABLET_DATA_TOMBSTONED, std::nullopt,
      MonoDelta::FromSeconds(30)));

  // Now add server 2 back as a learner to the peers.
  LOG(INFO) << "Adding back Peer " << tserver->uuid();
  ASSERT_OK(AddServer(
      initial_leader, tablet_id_, tserver, member_type, std::nullopt, MonoDelta::FromSeconds(10)));

  // Only wait for TS 0 and 1 to agree that the new change config op (ADD_SERVER for server 2)
  // has been replicated.
  ASSERT_OK(WaitForServersToAgree(
      MonoDelta::FromSeconds(60), active_tablet_servers, tablet_id_, ++cur_log_index));

  // Now try to remove server 1 from the configuration. This should pass.
  LOG(INFO) << "Removing tserver with uuid " << tservers[1]->uuid();
  auto status = RemoveServer(
      initial_leader, tablet_id_, tservers[1], std::nullopt, MonoDelta::FromSeconds(10), NULL,
      false /* retry */);
  ASSERT_OK(status);
}

// In this test we are testing that a REMOVE_SERVER operation succeeds whenever the committed
// config contains a PRE_VOTER or PRE_OBSERVER mode and it's the same server we are trying to
// remove.
void RaftConsensusITest::TestRemoveTserverInTransitionSucceeds(PeerMemberType member_type) {
  ASSERT_TRUE(member_type == PeerMemberType::PRE_VOTER ||
              member_type == PeerMemberType::PRE_OBSERVER);

  ANNOTATE_UNPROTECTED_WRITE(FLAGS_num_tablet_servers) = 3;
  vector<string> ts_flags = {
    "--enable_leader_failure_detection=false"s,
    "--TEST_skip_change_role"s,
  };
  vector<string> master_flags = {
    "--catalog_manager_wait_for_new_tablets_to_elect_leader=false"s,
    "--use_create_table_leader_hint=false"s,
  };
  ASSERT_NO_FATALS(BuildAndStart(ts_flags, master_flags));

  vector<TServerDetails*> tservers = TServerDetailsVector(tablet_servers_);
  ASSERT_EQ(FLAGS_num_tablet_servers, tservers.size());

  // Elect server 0 as leader and wait for log index 1 to propagate to all servers.
  TServerDetails* initial_leader = tservers[0];
  const MonoDelta timeout = MonoDelta::FromSeconds(10);
  ASSERT_OK(StartElection(initial_leader, tablet_id_, timeout));
  ASSERT_OK(WaitForServersToAgree(timeout, tablet_servers_, tablet_id_, 1));
  ASSERT_OK(WaitUntilCommittedOpIdIndexIs(1, initial_leader, tablet_id_, timeout));

  // The server we will remove and then bring back.
  TServerDetails* tserver = tservers[2];

  // Kill the master, so we can change the config without interference.
  cluster_->master()->Shutdown();

  // Now remove server 2 from the configuration.
  auto active_tablet_servers = CreateTabletServerMapUnowned(tablet_servers_);
  LOG(INFO) << "Removing tserver with uuid " << tserver->uuid();
  ASSERT_OK(
      RemoveServer(initial_leader, tablet_id_, tserver, std::nullopt, MonoDelta::FromSeconds(10)));
  ASSERT_EQ(1, active_tablet_servers.erase(tserver->uuid()));
  int64_t cur_log_index = 2;
  ASSERT_OK(WaitForServersToAgree(
      MonoDelta::FromSeconds(10), active_tablet_servers, tablet_id_, cur_log_index));
  ASSERT_OK(WaitUntilCommittedOpIdIndexIs(cur_log_index, initial_leader, tablet_id_, timeout));

  ASSERT_OK(DeleteTablet(
      tserver, tablet_id_, tablet::TABLET_DATA_TOMBSTONED, std::nullopt,
      MonoDelta::FromSeconds(30)));

  // Now add server 2 back in PRE_VOTER or PRE_OBSERVER mode. This server will never transition to
  // VOTER or OBSERVER because flag TEST_skip_change_role is set.
  LOG(INFO) << "Adding back Peer " << tserver->uuid();
  ASSERT_OK(AddServer(
      initial_leader, tablet_id_, tserver, member_type, std::nullopt, MonoDelta::FromSeconds(10)));

  // Only wait for TS 0 and 1 to agree that the new change config op (ADD_SERVER for server 2)
  // has been replicated.
  ASSERT_OK(WaitForServersToAgree(
      MonoDelta::FromSeconds(60), active_tablet_servers, tablet_id_, ++cur_log_index));

  // Now try to remove server 2 from the configuration. This should succeed.
  LOG(INFO) << "Removing tserver with uuid " << tservers[2]->uuid();
  ASSERT_OK(RemoveServer(
      initial_leader, tablet_id_, tservers[2], std::nullopt, MonoDelta::FromSeconds(10)));
}

// A live PRE_VOTER/PRE_OBSERVER may still be in remote bootstrap, so stepdown must wait. Once that
// peer is unreachable for follower_unavailable_considered_failed_sec, it must not block transfer.
void RaftConsensusITest::TestStepDownWhenServerInTransition(PeerMemberType member_type) {
  ASSERT_TRUE(member_type == PeerMemberType::PRE_VOTER ||
              member_type == PeerMemberType::PRE_OBSERVER);

  ANNOTATE_UNPROTECTED_WRITE(FLAGS_num_tablet_servers) = 3;
  const int kUnavailableSec = 5;
  vector<string> ts_flags = {
    "--enable_leader_failure_detection=false"s,
    "--TEST_skip_change_role"s,
    "--evict_failed_followers=false"s,
    // Validator requires follower_unavailable >= heartbeat * missed_periods (6s under TSAN).
    "--raft_heartbeat_interval_ms=500"s,
    Format("--follower_unavailable_considered_failed_sec=$0", kUnavailableSec),
  };
  vector<string> master_flags = {
    "--catalog_manager_wait_for_new_tablets_to_elect_leader=false"s,
    "--use_create_table_leader_hint=false"s,
  };
  ASSERT_NO_FATALS(BuildAndStart(ts_flags, master_flags));

  vector<TServerDetails*> tservers = TServerDetailsVector(tablet_servers_);
  ASSERT_EQ(FLAGS_num_tablet_servers, tservers.size());

  TServerDetails* initial_leader = tservers[0];
  const MonoDelta timeout = MonoDelta::FromSeconds(10);
  ASSERT_OK(StartElection(initial_leader, tablet_id_, timeout));
  ASSERT_OK(WaitForServersToAgree(timeout, tablet_servers_, tablet_id_, 1));
  ASSERT_OK(WaitUntilCommittedOpIdIndexIs(1, initial_leader, tablet_id_, timeout));

  const string initial_leader_uuid = initial_leader->uuid();
  const string new_leader_uuid = tservers[1]->uuid();
  const string extra_voter_uuid = tservers[2]->uuid();

  ASSERT_OK(cluster_->AddTabletServer());
  ASSERT_OK(cluster_->WaitForTabletServerCount(4, timeout));
  tablet_servers_ = ASSERT_RESULT(itest::CreateTabletServerMap(cluster_.get()));
  initial_leader = tablet_servers_[initial_leader_uuid].get();
  TServerDetails* tserver_to_add = tablet_servers_[cluster_->tablet_server(3)->uuid()].get();
  auto active_tablet_servers = CreateTabletServerMapUnowned(
      tablet_servers_, {tserver_to_add->uuid()});

  // TEST_skip_change_role keeps this peer in PRE_VOTER/PRE_OBSERVER after ADD_SERVER commits.
  ASSERT_OK(AddServer(
      initial_leader, tablet_id_, tserver_to_add, member_type, std::nullopt, timeout));
  ASSERT_OK(WaitForServersToAgree(
      MonoDelta::FromSeconds(60), active_tablet_servers, tablet_id_, /* minimum_index = */ 2));
  ASSERT_OK(WaitUntilCommittedConfigMemberTypeIs(1, initial_leader, tablet_id_, timeout,
                                                 member_type));

  TabletServerErrorPB error;
  Status s = LeaderStepDown(
      initial_leader, tablet_id_, tablet_servers_[new_leader_uuid].get(), timeout,
      /* disable_graceful_transition = */ false, &error);
  ASSERT_TRUE(s.IsIllegalState()) << s;
  ASSERT_EQ(TabletServerErrorPB::LEADER_NOT_READY_TO_STEP_DOWN, error.code());

  cluster_->tablet_server(3)->Shutdown();

  // Config change re-enters LEADER mode. Must not restart the dead PRE_* liveness clock.
  ASSERT_OK(WaitFor(
      [&]() -> Result<bool> {
        TabletServerErrorPB::Code remove_error = TabletServerErrorPB::UNKNOWN_ERROR;
        auto status = RemoveServer(
            initial_leader, tablet_id_, tablet_servers_[extra_voter_uuid].get(), std::nullopt,
            timeout, &remove_error, /* retry = */ false);
        if (status.ok()) {
          return true;
        }
        if (remove_error == TabletServerErrorPB::LEADER_NOT_READY_CHANGE_CONFIG) {
          return false;
        }
        return status;
      },
      30s * kTimeMultiplier, "remove extra voter after transitioning peer became unreachable"));
  active_tablet_servers.erase(extra_voter_uuid);
  ASSERT_OK(WaitForServersToAgree(
      MonoDelta::FromSeconds(60), active_tablet_servers, tablet_id_, /* minimum_index = */ 3));

  ASSERT_OK(WaitFor(
      [&]() -> Result<bool> {
        TabletServerErrorPB stepdown_error;
        auto status = LeaderStepDown(
            initial_leader, tablet_id_, tablet_servers_[new_leader_uuid].get(), timeout,
            /* disable_graceful_transition = */ false, &stepdown_error);
        if (status.ok()) {
          return true;
        }
        if (stepdown_error.code() == TabletServerErrorPB::LEADER_NOT_READY_TO_STEP_DOWN) {
          return false;
        }
        return status;
      },
      30s * kTimeMultiplier, "stepdown after transitioning peer became unreachable"));
  TServerDetails* new_leader = nullptr;
  ASSERT_OK(FindTabletLeader(active_tablet_servers, tablet_id_, timeout, &new_leader));
  ASSERT_EQ(new_leader_uuid, new_leader->uuid());
}

// Test that the leader doesn't crash if one of its followers has
// fallen behind so far that the logs necessary to catch it up
// have been GCed.
//
// In a real cluster, this will eventually cause the follower to be
// evicted/replaced. In any case, the leader should not crash.
//
// We also ensure that, when the leader stops writing to the follower,
// the follower won't disturb the other nodes when it attempts to elect
// itself.
//
// This is a regression test for KUDU-775 and KUDU-562.
TEST_F(RaftConsensusITest, TestFollowerFallsBehindLeaderGC) {
  // Disable follower eviction to maintain the original intent of this test.
  vector<string> extra_flags = { "--evict_failed_followers=false" };
  AddFlagsForLogRolls(&extra_flags);  // For CauseFollowerToFallBehindLogGC().
  ASSERT_NO_FATALS(BuildAndStart(extra_flags, std::vector<std::string>()));

  string leader_uuid;
  int64_t orig_term;
  string follower_uuid;
  ASSERT_NO_FATALS(CauseFollowerToFallBehindLogGC(&leader_uuid, &orig_term, &follower_uuid));

  // Wait for remaining majority to agree.
  auto active_tablet_servers = CreateTabletServerMapUnowned(tablet_servers_);
  ASSERT_EQ(3, active_tablet_servers.size());
  ASSERT_EQ(1, active_tablet_servers.erase(follower_uuid));
  ASSERT_OK(WaitForServersToAgree(MonoDelta::FromSeconds(30), active_tablet_servers, tablet_id_,
                                  1));

  if (AllowSlowTests()) {
    // Sleep long enough that the "abandoned" server's leader election interval
    // will trigger several times. Then, verify that the term has not increased.
    // This ensures that the other servers properly ignore the election requests
    // from the abandoned node.
    // TODO: would be nicer to use an RPC to check the current term of the
    // abandoned replica, and wait until it has incremented a couple of times.
    SleepFor(MonoDelta::FromSeconds(5));
    TServerDetails* leader = tablet_servers_[leader_uuid].get();
    auto op_id = ASSERT_RESULT(GetLastOpIdForReplica(
        tablet_id_, leader, consensus::RECEIVED_OPID, MonoDelta::FromSeconds(10)));
    ASSERT_EQ(orig_term, op_id.term)
      << "expected the leader to have not advanced terms but has op " << op_id;
  }
}

int RaftConsensusITest::RestartAnyCrashedTabletServers() {
  int restarted = 0;
  for (size_t i = 0; i < cluster_->num_tablet_servers(); i++) {
    if (!cluster_->tablet_server(i)->IsProcessAlive()) {
      LOG(INFO) << "TS " << i << " appears to have crashed. Restarting.";
      cluster_->tablet_server(i)->Shutdown();
      CHECK_OK(WaitFor([&]() {
        return cluster_->tablet_server(i)->Restart().ok();
      }, 20s * kTimeMultiplier, "restarting tablet server"));
      restarted++;
    }
  }
  return restarted;
}

void RaftConsensusITest::AssertNoTabletServersCrashed() {
  for (size_t i = 0; i < cluster_->num_tablet_servers(); i++) {
    if (cluster_->tablet_server(i)->IsShutdown()) continue;

    ASSERT_TRUE(cluster_->tablet_server(i)->IsProcessAlive())
      << "Tablet server " << i << " crashed";
  }
}

// This test starts several tablet servers, and configures them with
// fault injection so that the leaders frequently crash just before
// sending RPCs to followers.
//
// This can result in various scenarios where leaders crash right after
// being elected and never succeed in replicating their first operation.
// For example, KUDU-783 reproduces from this test approximately 5% of the
// time on a slow-test debug build.
TEST_F(RaftConsensusITest, InsertWithCrashyNodes) {
  int kCrashesToCause = 3;
  vector<string> ts_flags, master_flags;
  if (AllowSlowTests()) {
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_num_tablet_servers) = 7;
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_num_replicas) = 7;
    kCrashesToCause = 15;
    master_flags.push_back("--replication_factor=7");
  }

  // Crash 5% of the time just before sending an RPC. With 7 servers,
  // this means we crash about 30% of the time before we've fully
  // replicated the NO_OP at the start of the term.
  ts_flags.push_back("--TEST_fault_crash_on_leader_request_fraction=0.05");

  // Inject latency to encourage the replicas to fall out of sync
  // with each other.
  ts_flags.push_back("--log_inject_latency");
  ts_flags.push_back("--log_inject_latency_ms_mean=30");
  ts_flags.push_back("--log_inject_latency_ms_stddev=60");

  // Make leader elections faster so we get through more cycles of
  // leaders.
  ts_flags.push_back("--raft_heartbeat_interval_ms=100");

  // Avoid preallocating segments since bootstrap is a little bit
  // faster if it doesn't have to scan forward through the preallocated
  // log area.
  ts_flags.push_back("--log_preallocate_segments=false");

  CreateCluster("raft_consensus-itest-cluster", ts_flags, master_flags);

  TestYcqlWorkload workload(cluster_.get());
  workload.set_timeout_allowed(true);
  workload.set_write_timeout_millis(1000);
  workload.set_num_write_threads(10);
  workload.set_write_batch_size(1);
  workload.set_sequential_write(true);
  workload.Setup(client::YBTableType::YQL_TABLE_TYPE);
  workload.Start();

  int num_crashes = 0;
  while (num_crashes < kCrashesToCause &&
         workload.rows_inserted() < 100) {
    num_crashes += RestartAnyCrashedTabletServers();
    SleepFor(MonoDelta::FromMilliseconds(10));
  }

  workload.StopAndJoin();

  // After we stop the writes, we can still get crashes because heartbeats could
  // trigger the fault path. So, disable the faults and restart one more time.
  for (size_t i = 0; i < cluster_->num_tablet_servers(); i++) {
    ExternalTabletServer* ts = cluster_->tablet_server(i);
    vector<string>* flags = ts->mutable_flags();
    bool removed_flag = false;
    for (auto it = flags->begin(); it != flags->end(); ++it) {
      if (HasPrefixString(*it, "--TEST_fault_crash")) {
        flags->erase(it);
        removed_flag = true;
        break;
      }
    }
    ASSERT_TRUE(removed_flag) << "could not remove flag from TS " << i
                              << "\nFlags:\n" << *flags;
    ts->Shutdown();
    CHECK_OK(ts->Restart());
  }

  // Ensure that the replicas converge.
  // We don't know exactly how many rows got inserted, since the writer
  // probably saw many errors which left inserts in indeterminate state.
  // But, we should have at least as many as we got confirmation for.
  ClusterVerifier cluster_verifier(cluster_.get());
  ASSERT_NO_FATALS(cluster_verifier.CheckCluster());
  ASSERT_NO_FATALS(cluster_verifier.CheckRowCount(workload.table_name(), ClusterVerifier::AT_LEAST,
                            workload.rows_inserted()));
}

// This test sets all of the election timers to be very short, resulting
// in a lot of churn. We expect to make some progress and not diverge or
// crash, despite the frequent re-elections and races.
TEST_F(RaftConsensusITest, TestChurnyElections) {
  DoTestChurnyElections(WITHOUT_NOTIFICATION_LATENCY);
}

// The same test, except inject artificial latency when propagating notifications
// from the queue back to consensus. This can reproduce bugs like KUDU-1078 which
// normally only appear under high load. TODO: Re-enable once we get to the
// bottom of KUDU-1078.
TEST_F(RaftConsensusITest, DISABLED_TestChurnyElections_WithNotificationLatency) {
  DoTestChurnyElections(WITH_NOTIFICATION_LATENCY);
}

void RaftConsensusITest::DoTestChurnyElections(bool with_latency) {
  vector<string> ts_flags, master_flags;

  // On TSAN builds, we need to be a little bit less churny in order to make
  // any progress at all.
  ts_flags.push_back(Format("--raft_heartbeat_interval_ms=$0", NonTsanVsTsan(5, 25)));
  ts_flags.push_back("--never_fsync");
  if (with_latency) {
    ts_flags.push_back("--consensus_inject_latency_ms_in_notifications=50");
  }

  CreateCluster("raft_consensus-itest-cluster", ts_flags, master_flags);

  TestYcqlWorkload workload(cluster_.get());
  workload.set_timeout_allowed(true);
  workload.set_write_timeout_millis(100);
  workload.set_num_write_threads(2);
  workload.set_write_batch_size(1);
  workload.set_sequential_write(true);
  workload.Setup();
  workload.Start();

  // Run for either a prescribed number of writes, or 30 seconds,
  // whichever comes first. This prevents test timeouts on slower
  // build machines, TSAN builds, etc.
  Stopwatch sw;
  sw.start();
  const int kNumWrites = AllowSlowTests() ? 10000 : 1000;
  while (workload.rows_inserted() < kNumWrites &&
         (sw.elapsed().wall_seconds() < 30 ||
          // If no rows are inserted, run a little longer.
          (workload.rows_inserted() == 0 && sw.elapsed().wall_seconds() < 90))) {
    SleepFor(MonoDelta::FromMilliseconds(10));
    ASSERT_NO_FATALS(AssertNoTabletServersCrashed());
  }
  workload.StopAndJoin();
  LOG(INFO) << "rows_inserted=" << workload.rows_inserted();
  ASSERT_GT(workload.rows_inserted(), 0) << "No rows inserted";

  // Ensure that the replicas converge.
  // We don't know exactly how many rows got inserted, since the writer
  // probably saw many errors which left inserts in indeterminate state.
  // But, we should have at least as many as we got confirmation for.
  ClusterVerifier cluster_verifier(cluster_.get());
  ASSERT_NO_FATALS(cluster_verifier.CheckCluster());
  ASSERT_NO_FATALS(cluster_verifier.CheckRowCount(
      workload.table_name(), ClusterVerifier::AT_LEAST, workload.rows_inserted()));
  ASSERT_NO_FATALS(AssertNoTabletServersCrashed());
}

TEST_F(RaftConsensusITest, MultiThreadedInsertWithFailovers) {
  int kNumElections = FLAGS_num_replicas;
  vector<string> master_flags;

  if (AllowSlowTests()) {
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_num_tablet_servers) = 7;
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_num_replicas) = 7;
    kNumElections = 3 * FLAGS_num_replicas;
    master_flags.push_back("--replication_factor=7");
  }

  // Reset consensus rpc timeout to the default value or the election might fail often.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_consensus_rpc_timeout_ms) = 1000;

  // Start a 7 node configuration cluster (since we can't bring leaders back we start with a
  // higher replica count so that we kill more leaders).

  ASSERT_NO_FATALS(BuildAndStart({}, master_flags));

  OverrideFlagForSlowTests(
      "client_inserts_per_thread",
      Format("$0", (FLAGS_client_inserts_per_thread * 100)));
  OverrideFlagForSlowTests(
      "client_num_batches_per_thread",
      Format("$0", (FLAGS_client_num_batches_per_thread * 100)));

  int num_threads = FLAGS_num_client_threads;
  int64_t total_num_rows = num_threads * FLAGS_client_inserts_per_thread;

  // We create 2 * (kNumReplicas - 1) latches so that we kill the same node at least
  // twice.
  vector<CountDownLatch*> latches;
  for (int i = 1; i < kNumElections; i++) {
    latches.push_back(new CountDownLatch((i * total_num_rows)  / kNumElections));
  }

  for (int i = 0; i < num_threads; i++) {
    scoped_refptr<yb::Thread> new_thread;
    CHECK_OK(yb::Thread::Create("test", Format("ts-test$0", i),
                                  &RaftConsensusITest::InsertTestRowsRemoteThread,
                                  this, i * FLAGS_client_inserts_per_thread,
                                  FLAGS_client_inserts_per_thread,
                                  FLAGS_client_num_batches_per_thread,
                                  latches,
                                  &new_thread));
    threads_.push_back(new_thread);
  }

  for (CountDownLatch* latch : latches) {
    latch->Wait();
    StopOrKillLeaderAndElectNewOne();
  }

  for (scoped_refptr<yb::Thread> thr : threads_) {
    CHECK_OK(ThreadJoiner(thr.get()).Join());
  }

  ASSERT_ALL_REPLICAS_AGREE(FLAGS_client_inserts_per_thread * FLAGS_num_client_threads);
  STLDeleteElements(&latches);
}

// Test automatic leader election by killing leaders.
TEST_F(RaftConsensusITest, TestAutomaticLeaderElection) {
  vector<string> master_flags;
  if (AllowSlowTests()) {
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_num_tablet_servers) = 5;
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_num_replicas) = 5;
    master_flags.push_back("--replication_factor=5");
  }
  ASSERT_NO_FATALS(BuildAndStart({}, master_flags));

  TServerDetails* leader;
  ASSERT_OK(GetLeaderReplicaWithRetries(tablet_id_, &leader));

  unordered_set<TServerDetails*> killed_leaders;

  const int kNumLeadersToKill = FLAGS_num_replicas / 2;
  const int kFinalNumReplicas = FLAGS_num_replicas / 2 + 1;

  for (int leaders_killed = 0; leaders_killed < kFinalNumReplicas; leaders_killed++) {
    LOG(INFO) << Format("Writing data to leader of $0-node config ($1 alive)...",
                        FLAGS_num_replicas, FLAGS_num_replicas - leaders_killed);

    ASSERT_NO_FATALS(InsertTestRowsRemoteThread(
        leaders_killed * FLAGS_client_inserts_per_thread,
        FLAGS_client_inserts_per_thread,
        FLAGS_client_num_batches_per_thread,
        vector<CountDownLatch*>()));

    // At this point, the writes are flushed but the commit index may not be
    // propagated to all replicas. We kill the leader anyway.
    if (leaders_killed < kNumLeadersToKill) {
      LOG(INFO) << "Killing current leader " << leader->instance_id.permanent_uuid() << "...";
      cluster_->tablet_server_by_uuid(leader->uuid())->Shutdown();
      InsertOrDie(&killed_leaders, leader);

      LOG(INFO) << "Waiting for new guy to be elected leader.";
      ASSERT_OK(GetLeaderReplicaWithRetries(tablet_id_, &leader));
    }
  }

  // Restart every node that was killed, and wait for the nodes to converge.
  for (TServerDetails* killed_node : killed_leaders) {
    CHECK_OK(cluster_->tablet_server_by_uuid(killed_node->uuid())->Restart());
  }
  // Verify the data on the remaining replicas.
  ASSERT_ALL_REPLICAS_AGREE(FLAGS_client_inserts_per_thread * kFinalNumReplicas);
}

// Single-replica leader election test.
TEST_F(RaftConsensusITest, TestAutomaticLeaderElectionOneReplica) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_num_tablet_servers) = 1;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_num_replicas) = 1;
  ASSERT_NO_FATALS(BuildAndStart({}, {"--replication_factor=1"}));

  TServerDetails* leader;
  ASSERT_OK(GetLeaderReplicaWithRetries(tablet_id_, &leader));
}

namespace {

constexpr int kFailoverTestHeartbeatMs = NonTsanVsTsan(500, 1000);
constexpr int kFailoverTestMissedHeartbeatPeriods = 6;
constexpr int kFailoverTestMinElectionTimeoutMs =
    kFailoverTestHeartbeatMs * kFailoverTestMissedHeartbeatPeriods;
// A slow failover is rare but not impossible: two candidates can still time out or retry within an
// RPC hop of each other. Before the fixes for #40577 most kills were slow, so allowing a third of
// the iterations keeps both false failures and missed regressions rare.
constexpr int kFailoverTestIterations = 10;
constexpr int kFailoverTestMaxSlowFailovers = 3;

} // namespace

Result<int64_t> RaftConsensusITest::SumConcurrentElectionLosses(
    const vector<TServerDetails*>& replicas) {
  int64_t sum = 0;
  for (auto* replica : replicas) {
    sum += VERIFY_RESULT(cluster_->tablet_server_by_uuid(replica->uuid())->GetMetric<int64>(
        &METRIC_ENTITY_server, "yb.tabletserver", &METRIC_raft_concurrent_election_losses,
        "value"));
  }
  return sum;
}

void RaftConsensusITest::CountSlowFailovers(
    double max_jitter_fraction, MonoDelta max_failover_time, int* slow_failovers,
    int64_t* concurrent_election_losses, int delay_vote_ms) {
  // Successful writes to wait for before each kill.
  constexpr int64_t kMinWrites = 10;

  ASSERT_NO_FATALS(BuildAndStart(
      {
        Format("--raft_heartbeat_interval_ms=$0", kFailoverTestHeartbeatMs),
        Format("--leader_failure_max_missed_heartbeat_periods=$0",
               kFailoverTestMissedHeartbeatPeriods),
        Format("--leader_failure_detection_max_jitter_fraction=$0", max_jitter_fraction),
        Format("--TEST_delay_vote_ms=$0", delay_vote_ms),
        // The scenario needs writes in flight; don't let a nearly full test host reject them.
        "--reject_writes_min_disk_space_pct=0",
      },
      {"--enable_load_balancing=false"}));

  std::atomic<int64_t> successful_writes{0};
  TestThreadHolder thread_holder;
  thread_holder.AddThreadFunctor([this, &stop = thread_holder.stop_flag(), &successful_writes] {
    client::TableHandle table;
    ASSERT_OK(table.Open(kTableName, client_.get()));
    auto session = client_->NewSession(5s);
    for (int32_t key = 0; !stop.load(std::memory_order_acquire); ++key) {
      auto op = table.NewWriteOp(session->arena(), QLWriteRequestPB::QL_STMT_INSERT);
      auto* const req = op->mutable_request();
      QLAddInt32HashValue(req, key);
      table.AddInt32ColumnValue(req, "int_val", key);
      table.AddStringColumnValue(req, "string_val", "v");
      session->Apply(op);
      // Writes fail while there is no leader; keep going.
      const auto status = session->TEST_Flush();
      if (status.ok()) {
        successful_writes.fetch_add(1, std::memory_order_relaxed);
      } else {
        YB_LOG_EVERY_N_SECS(WARNING, 1) << "Write failed: " << status;
      }
    }
  });

  *slow_failovers = 0;
  *concurrent_election_losses = 0;
  for (int i = 0; i < kFailoverTestIterations; ++i) {
    SCOPED_TRACE(Format("Iteration $0", i));
    TServerDetails* leader;
    ASSERT_OK(GetLeaderReplicaWithRetries(tablet_id_, &leader));
    vector<TServerDetails*> followers;
    GetOnlyLiveFollowerReplicas(tablet_id_, &followers);
    ASSERT_EQ(followers.size(), static_cast<size_t>(FLAGS_num_replicas - 1));
    // Kill the leader only while writes are flowing, so that the followers' failure detectors are
    // snoozed by the same requests.
    const auto writes_before = successful_writes.load(std::memory_order_relaxed);
    ASSERT_OK(WaitFor([&] {
      return successful_writes.load(std::memory_order_relaxed) >= writes_before + kMinWrites;
    }, 30s, "Writes in flight before killing the leader"));

    const auto losses_before = ASSERT_RESULT(SumConcurrentElectionLosses(followers));

    // Shutdown() SIGKILLs the leader right away, so timing from before the call can only
    // overstate the failover.
    const auto kill_time = MonoTime::Now();
    auto* leader_ets = cluster_->tablet_server_by_uuid(leader->uuid());
    leader_ets->Shutdown();

    TServerDetails* new_leader = nullptr;
    ASSERT_OK(WaitFor([&]() -> Result<bool> {
      for (auto* follower : followers) {
        consensus::ConsensusStatePB cstate;
        if (itest::GetConsensusState(
                follower, tablet_id_, consensus::CONSENSUS_CONFIG_ACTIVE, 500ms, &cstate).ok() &&
            cstate.leader_uuid() == follower->uuid()) {
          new_leader = follower;
          return true;
        }
      }
      return false;
    }, 60s, "New leader elected", 20ms, 1.0));
    const auto failover_time = MonoTime::Now() - kill_time;
    *concurrent_election_losses +=
        ASSERT_RESULT(SumConcurrentElectionLosses(followers)) - losses_before;

    LOG(INFO) << "Iteration " << i << ": failover from " << leader->uuid() << " to "
              << new_leader->uuid() << " took " << failover_time;
    if (failover_time > max_failover_time) {
      ++*slow_failovers;
      LOG(WARNING) << "Slow failover: " << failover_time << " > " << max_failover_time;
    }

    // Start the next iteration with every replica caught up to the new leader. Writes keep the
    // leader's index moving, so wait for each replica to reach it rather than for all to agree.
    ASSERT_OK(leader_ets->Restart());
    const auto leader_index = ASSERT_RESULT(GetLastOpIdForReplica(
        tablet_id_, new_leader, consensus::RECEIVED_OPID, 10s)).index;
    for (const auto& entry : tablet_servers_) {
      auto* const ts = entry.second.get();
      ASSERT_OK(WaitFor([&]() -> Result<bool> {
        auto op_id = GetLastOpIdForReplica(tablet_id_, ts, consensus::RECEIVED_OPID, 500ms);
        return op_id.ok() && op_id->index >= leader_index;
      }, 60s, Format("Replica $0 caught up to index $1", ts->uuid(), leader_index)));
    }
  }

  thread_holder.Stop();
  LOG(INFO) << "Slow failovers: " << *slow_failovers
            << ", elections lost to concurrent candidates: " << *concurrent_election_losses;
}

// Kills the leader of a tablet that is taking writes and checks how long a follower takes to
// become leader. A failover should take one randomized election timeout, which the bound allows
// with half a minimum election timeout of slack; a second full election timeout, which a split
// vote used to cost, exceeds it.
TEST_F(RaftConsensusITest, FailoverTimeAfterLeaderKill) {
  constexpr double kMaxJitterFraction = 0.25;
  const auto max_failover_time = MonoDelta::FromMilliseconds(
      kFailoverTestMinElectionTimeoutMs + kFailoverTestHeartbeatMs * kMaxJitterFraction +
      kFailoverTestMinElectionTimeoutMs / 2);
  int slow_failovers = 0;
  int64_t concurrent_election_losses = 0;
  ASSERT_NO_FATALS(CountSlowFailovers(
      kMaxJitterFraction, max_failover_time, &slow_failovers, &concurrent_election_losses,
      /* delay_vote_ms= */ 0));
  ASSERT_LE(slow_failovers, kFailoverTestMaxSlowFailovers)
      << "Failovers slower than " << max_failover_time << " out of " << kFailoverTestIterations;
}

// Same as FailoverTimeAfterLeaderKill, but without the election timeout jitter, so the followers
// time out together and most failovers hit a split vote. The losing candidates retry within a
// heartbeat interval instead of after another election timeout.
TEST_F(RaftConsensusITest, FailoverTimeAfterSplitVote) {
  // The followers time out a few ms apart. A split vote takes both to win their pre-elections and
  // start real elections before either handles the other's vote request (#40767), which without
  // a delay happens only when they time out within an RPC hop. The delay widens that window to
  // itself.
  constexpr int kDelayVoteMs = 20;
  const auto max_failover_time = MonoDelta::FromMilliseconds(
      kFailoverTestMinElectionTimeoutMs + kFailoverTestHeartbeatMs +
      kFailoverTestMinElectionTimeoutMs / 2);
  int slow_failovers = 0;
  int64_t concurrent_election_losses = 0;
  ASSERT_NO_FATALS(CountSlowFailovers(/* max_jitter_fraction= */ 0, max_failover_time,
                                      &slow_failovers, &concurrent_election_losses,
                                      kDelayVoteMs));
  ASSERT_LE(slow_failovers, kFailoverTestMaxSlowFailovers)
      << "Failovers slower than " << max_failover_time << " out of " << kFailoverTestIterations;
  // Otherwise the test didn't exercise the retry.
  ASSERT_GT(concurrent_election_losses, 0);
}

void RaftConsensusITest::StubbornlyWriteSameRowThread(int replica_idx, const AtomicBool* finish) {
  vector<TServerDetails*> servers = TServerDetailsVector(tablet_servers_);

  CHECK_LT(replica_idx, servers.size());
  TServerDetails* ts = servers[replica_idx];

  // Manually construct an RPC to our target replica. We expect most of the calls
  // to fail either with an "already present" or an error because we are writing
  // to a follower. That's OK, though - what we care about for this test is
  // just that the operations Apply() in the same order everywhere (even though
  // in this case the result will just be an error).
  WriteRequestPB req;
  WriteResponsePB resp;
  RpcController rpc;
  req.set_tablet_id(tablet_id_);
  AddTestRowInsert(kTestRowKey, kTestRowIntVal, "hello world", &req);

  while (!finish->Load()) {
    resp.Clear();
    rpc.Reset();
    rpc.set_timeout(MonoDelta::FromSeconds(10));
    WARN_NOT_OK(ts->tserver_proxy->Write(req, &resp, &rpc), "Write failed");
    VLOG(1) << "Response from server " << replica_idx << ": "
            << resp.ShortDebugString();
  }
}

// Regression test for KUDU-597, an issue where we could mis-order operations on
// a machine if the following sequence occurred:
//  1) Replica is a FOLLOWER
//  2) A client request hits the machine
//  3) It receives some operations from the current leader
//  4) It gets elected LEADER
// In this scenario, it would incorrectly sequence the client request's PREPARE phase
// before the operations received in step (3), even though the correct behavior would be
// to either reject them or sequence them after those operations, because the operation
// index is higher.
//
// The test works by setting up three replicas and manually hammering them with write
// requests targeting a single row. If the bug exists, then OperationOrderVerifier
// will trigger an assertion because the prepare order and the op indexes will become
// misaligned.
TEST_F(RaftConsensusITest, VerifyTransactionOrder) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_num_tablet_servers) = 3;
  ASSERT_NO_FATALS(BuildAndStart(vector<string>()));

  AtomicBool finish(false);
  for (int i = 0; i < FLAGS_num_tablet_servers; i++) {
    scoped_refptr<yb::Thread> new_thread;
    CHECK_OK(yb::Thread::Create("test", Format("ts-test$0", i),
                                  &RaftConsensusITest::StubbornlyWriteSameRowThread,
                                  this, i, &finish, &new_thread));
    threads_.push_back(new_thread);
  }

  const int num_loops = AllowSlowTests() ? 10 : 1;
  for (int i = 0; i < num_loops; i++) {
    StopOrKillLeaderAndElectNewOne();
    SleepFor(MonoDelta::FromSeconds(1));
    ASSERT_OK(CheckTabletServersAreAlive(FLAGS_num_tablet_servers));
  }

  finish.Store(true);
  for (scoped_refptr<yb::Thread> thr : threads_) {
    CHECK_OK(ThreadJoiner(thr.get()).Join());
  }
}

void RaftConsensusITest::AddOp(const OpId& id, consensus::LWConsensusRequestPB* req) {
  auto* msg = req->add_ops();
  id.ToPB(msg->mutable_id());
  msg->set_hybrid_time(clock_->Now().ToUint64());
  msg->set_op_type(consensus::WRITE_OP);
  auto* write_req = msg->mutable_write();
  int32_t key = static_cast<int32_t>(id.index * 10000 + id.term);
  string str_val = Format("term: $0 index: $1", id.term, id.index);
  AddKVToPB(key, key + 10, str_val, write_req->mutable_write_batch());
}

// Regression test for KUDU-644:
// Triggers some complicated scenarios on the replica involving aborting and
// replacing transactions.
TEST_F(RaftConsensusITest, TestReplicaBehaviorViaRPC) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_num_tablet_servers) = 3;
  auto ts_flags = {
    "--enable_leader_failure_detection=false"s,
    "--propagate_safe_time=false"s,
    // Disable bounded stale reads because the
    // update consensus requests generated by this
    // test don't update the hybrid timesetamp, so
    // follower reads will always be stale.
    "--max_stale_read_bound_time_ms=0"s
  };
  auto master_flags = {
    "--catalog_manager_wait_for_new_tablets_to_elect_leader=false"s,
    "--use_create_table_leader_hint=false"s,
  };
  ASSERT_NO_FATALS(BuildAndStart(ts_flags, master_flags));

  // Kill all the servers but one.
  TServerDetails *replica_ts;
  vector<TServerDetails*> tservers = TServerDetailsVector(tablet_servers_);
  ASSERT_EQ(3, tservers.size());

  // Elect server 2 as leader and wait for log index 1 to propagate to all servers.
  ASSERT_OK(StartElection(tservers[2], tablet_id_, MonoDelta::FromSeconds(10)));
  ASSERT_OK(WaitForServersToAgree(MonoDelta::FromSeconds(10), tablet_servers_, tablet_id_, 1));

  replica_ts = tservers[0];
  cluster_->tablet_server_by_uuid(tservers[1]->uuid())->Shutdown();
  cluster_->tablet_server_by_uuid(tservers[2]->uuid())->Shutdown();

  LOG(INFO) << "================================== Cluster setup complete.";

  // Check that the 'term' metric is correctly exposed.
  {
    int64_t term_from_metric = ASSERT_RESULT(
        cluster_->tablet_server_by_uuid(replica_ts->uuid())->GetMetric<int64>(
            &METRIC_ENTITY_tablet,
            nullptr,
            &METRIC_raft_term,
            "value"));
    ASSERT_EQ(term_from_metric, 1);
  }

  ConsensusServiceProxy* c_proxy = CHECK_NOTNULL(replica_ts->consensus_proxy.get());

  ThreadSafeArena arena;
  consensus::LWConsensusRequestPB req(&arena);
  consensus::LWConsensusResponsePB resp(&arena);
  RpcController rpc;

  LOG(INFO) << "Send a simple request with no ops.";
  req.ref_tablet_id(tablet_id_);
  req.ref_dest_uuid(replica_ts->uuid());
  req.ref_caller_uuid("fake_caller");
  req.set_caller_term(2);
  OpId(1, 1).ToPB(req.mutable_committed_op_id());
  OpId(1, 1).ToPB(req.mutable_preceding_id());

  ASSERT_OK(c_proxy->UpdateConsensus(req, &resp, &rpc));
  ASSERT_FALSE(resp.has_error()) << resp.ShortDebugString();

  LOG(INFO) << "Send some operations, but don't advance the commit index. They should not commit.";
  AddOp(OpId(2, 2), &req);
  AddOp(OpId(2, 3), &req);
  AddOp(OpId(2, 4), &req);
  rpc.Reset();
  ASSERT_OK(c_proxy->UpdateConsensus(req, &resp, &rpc));
  ASSERT_FALSE(resp.has_error()) << resp.ShortDebugString();

  LOG(INFO) << "We shouldn't read anything yet, because the ops should be pending.";
  {
    vector<string> results;
    ASSERT_NO_FATALS(ScanReplica(replica_ts->tserver_proxy.get(), &results));
    ASSERT_EQ(0, results.size()) << results;
  }

  LOG(INFO) << "Send op 2.6, but set preceding OpId to 2.4. "
            << "This is an invalid request, and the replica should reject it.";
  req.mutable_preceding_id()->CopyFrom(MakeOpId(2, 4));
  req.mutable_ops()->clear();
  AddOp(OpId(2, 6), &req);
  rpc.Reset();
  ASSERT_OK(c_proxy->UpdateConsensus(req, &resp, &rpc));
  ASSERT_TRUE(resp.has_error()) << resp.ShortDebugString();
  ASSERT_EQ(resp.error().status().message(),
            "New operation's index does not follow the previous op's index. "
            "Current: 2.6. Previous: 2.4");

  resp.Clear();
  req.mutable_ops()->clear();
  LOG(INFO) << "Send ops 3.5 and 2.6, then commit up to index 6, the replica "
            << "should fail because of the out-of-order terms.";
  req.mutable_preceding_id()->CopyFrom(MakeOpId(2, 4));
  AddOp(OpId(3, 5), &req);
  AddOp(OpId(2, 6), &req);
  rpc.Reset();
  ASSERT_OK(c_proxy->UpdateConsensus(req, &resp, &rpc));
  ASSERT_TRUE(resp.has_error()) << resp.ShortDebugString();
  ASSERT_EQ(resp.error().status().message(),
            "New operation's term is not >= than the previous op's term. "
            "Current: 2.6. Previous: 3.5");

  LOG(INFO) << "Regression test for KUDU-639";
  // If we send a valid request, but the
  // current commit index is higher than the data we're sending, we shouldn't
  // commit anything higher than the last op sent by the leader.
  //
  // To test, we re-send operation 2.3, with the correct preceding ID 2.2,
  // but we set the committed index to 2.4. This should only commit
  // 2.2 and 2.3.
  resp.Clear();
  req.mutable_ops()->clear();
  req.mutable_preceding_id()->CopyFrom(MakeOpId(2, 2));
  AddOp(OpId(2, 3), &req);
  req.mutable_committed_op_id()->CopyFrom(MakeOpId(2, 4));
  rpc.Reset();
  ASSERT_OK(c_proxy->UpdateConsensus(req, &resp, &rpc));
  ASSERT_FALSE(resp.has_error()) << resp.ShortDebugString();
  LOG(INFO) << "Verify only 2.2 and 2.3 are committed.";
  {
    vector<string> results;
    ASSERT_NO_FATALS(WaitForRowCount(replica_ts->tserver_proxy.get(), 2, &results));
    ASSERT_STR_CONTAINS(results[0], "term: 2 index: 2");
    ASSERT_STR_CONTAINS(results[1], "term: 2 index: 3");
  }

  resp.Clear();
  req.mutable_ops()->clear();
  LOG(INFO) << "Now send some more ops, and commit the earlier ones.";
  req.mutable_committed_op_id()->CopyFrom(MakeOpId(2, 4));
  req.mutable_preceding_id()->CopyFrom(MakeOpId(2, 4));
  AddOp(OpId(2, 5), &req);
  AddOp(OpId(2, 6), &req);
  rpc.Reset();
  ASSERT_OK(c_proxy->UpdateConsensus(req, &resp, &rpc));
  ASSERT_FALSE(resp.has_error()) << resp.ShortDebugString();

  LOG(INFO) << "Verify they are committed.";
  {
    vector<string> results;
    ASSERT_NO_FATALS(WaitForRowCount(replica_ts->tserver_proxy.get(), 3, &results));
    ASSERT_STR_CONTAINS(results[0], "term: 2 index: 2");
    ASSERT_STR_CONTAINS(results[1], "term: 2 index: 3");
    ASSERT_STR_CONTAINS(results[2], "term: 2 index: 4");
  }

  resp.Clear();
  req.mutable_ops()->clear();
  int leader_term = 2;
  const int kNumTerms = AllowSlowTests() ? 10000 : 100;
  while (leader_term < kNumTerms) {
    leader_term++;
    // Now pretend to be a new leader (term 3) and replace the earlier ops
    // without committing the new replacements.
    req.set_caller_term(leader_term);
    req.ref_caller_uuid("new_leader");
    req.mutable_preceding_id()->CopyFrom(MakeOpId(2, 4));
    req.mutable_ops()->clear();
    AddOp(OpId(leader_term, 5), &req);
    AddOp(OpId(leader_term, 6), &req);
    rpc.Reset();
    ASSERT_OK(c_proxy->UpdateConsensus(req, &resp, &rpc));
    ASSERT_FALSE(resp.has_error()) << "Req: " << req.ShortDebugString()
        << " Resp: " << resp.ShortDebugString();
  }

  LOG(INFO) << "Send an empty request from the newest term which should commit "
            << "the earlier ops.";
  {
    req.mutable_preceding_id()->CopyFrom(MakeOpId(leader_term, 6));
    req.mutable_committed_op_id()->CopyFrom(MakeOpId(leader_term, 6));
    req.mutable_ops()->clear();
    rpc.Reset();
    ASSERT_OK(c_proxy->UpdateConsensus(req, &resp, &rpc));
    ASSERT_FALSE(resp.has_error()) << resp.ShortDebugString();
  }

  LOG(INFO) << "Verify the new rows are committed.";
  {
    vector<string> results;
    ASSERT_NO_FATALS(WaitForRowCount(replica_ts->tserver_proxy.get(), 5, &results));
    SCOPED_TRACE(results);
    ASSERT_STR_CONTAINS(results[3], Format("term: $0 index: 5", leader_term));
    ASSERT_STR_CONTAINS(results[4], Format("term: $0 index: 6", leader_term));
  }
}

TEST_F(RaftConsensusITest, TestExpiredOperationWithSchemaChange) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_num_tablet_servers) = 3;

  vector<string> ts_flags = {
    "--enable_leader_failure_detection=false"s,
  };
  vector<string> master_flags = {
    "--catalog_manager_wait_for_new_tablets_to_elect_leader=false"s,
    "--use_create_table_leader_hint=false"s,
  };
  ASSERT_NO_FATALS(BuildAndStart(ts_flags, master_flags));

  vector<TServerDetails*> tservers = TServerDetailsVector(tablet_servers_);

  // Become leader.
  ASSERT_OK(StartElection(tservers[0], tablet_id_, MonoDelta::FromSeconds(10)));
  ASSERT_OK(WaitUntilLeader(tservers[0], tablet_id_, MonoDelta::FromSeconds(10)));
  ASSERT_OK(WaitForServersToAgree(MonoDelta::FromSeconds(10), tablet_servers_, tablet_id_, 1));

  // Make the the prepare thread to delay.
  auto* const stuck_ts = cluster_->tablet_server_by_uuid(tservers[0]->uuid());
  ASSERT_OK(cluster_->SetFlag(stuck_ts, "TEST_block_prepare_batch", "true"));
  // And the following write will also get delayed in prepare phase.
  ASSERT_NOK(WriteSimpleTestRow(
      tservers[0], tablet_id_, kTestRowKey, kTestRowIntVal, "foo", MonoDelta::FromSeconds(2)));

  LOG(INFO) << "Stepping down leader " << tservers[0];
  // Step down and verify that leadership gracefully transitions to a new leader
  // despite failure detection being disabled.
  bool allow_graceful_leader_transfer = true;
  ASSERT_OK(LeaderStepDown(
      tservers[0], tablet_id_, nullptr, MonoDelta::FromSeconds(10),
      !allow_graceful_leader_transfer));
  TServerDetails* new_leader_ts = nullptr;
  ASSERT_OK(
      FindTabletLeader(tablet_servers_, tablet_id_, MonoDelta::FromSeconds(10), &new_leader_ts));
  ASSERT_TRUE(new_leader_ts != nullptr);
  LOG(INFO) << "Identified new leader " << new_leader_ts;

  // Schema change.
  client::YBTableName index_name(YQL_DATABASE_CQL, "test", "TestExpiredOperationWithSchemaChange");
  ASSERT_OK(client_->CreateNamespaceIfNotExists(index_name.namespace_name()));
  auto client_schema = client::YBSchemaFromSchema(GetSimpleTestSchema());
  client::TableHandle table;
  ASSERT_OK(table.Open(kTableName, client_.get()));
  std::unique_ptr<client::YBTableCreator> table_creator(client_->NewTableCreator());
  ASSERT_OK(table_creator->table_name(index_name)
      .table_type(client::YBTableType::YQL_TABLE_TYPE)
      .indexed_table_id(table->id())
      .schema(&client_schema)
      .hash_schema(dockv::YBHashSchema::kMultiColumnHash)
      .timeout(MonoDelta::FromSeconds(10))
      .wait(true)
      .TEST_use_old_style_create_request()
      .Create());

  // The previous delayed write operation's term and schema version is less than the current.
  // Because of smaller term, we expect WriteQuery::Finish() will skip CHECK on schema version.
  ASSERT_OK(cluster_->SetFlag(stuck_ts, "TEST_block_prepare_batch", "false"));
  SleepFor(MonoDelta::FromMilliseconds(1000));
}

TEST_F(RaftConsensusITest, TestLeaderStepDown) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_num_tablet_servers) = 3;

  vector<string> ts_flags = {
    "--enable_leader_failure_detection=false"s,
  };
  vector<string> master_flags = {
    "--catalog_manager_wait_for_new_tablets_to_elect_leader=false"s,
    "--use_create_table_leader_hint=false"s,
  };
  ASSERT_NO_FATALS(BuildAndStart(ts_flags, master_flags));

  vector<TServerDetails*> tservers = TServerDetailsVector(tablet_servers_);

  // Start with no leader.
  Status s = GetReplicaStatusAndCheckIfLeader(tservers[0], tablet_id_, MonoDelta::FromSeconds(10));
  ASSERT_TRUE(s.IsIllegalState()) << "TS #0 should not be leader yet: " << s.ToString();

  // Become leader.
  ASSERT_OK(StartElection(tservers[0], tablet_id_, MonoDelta::FromSeconds(10)));
  ASSERT_OK(WaitUntilLeader(tservers[0], tablet_id_, MonoDelta::FromSeconds(10)));
  ASSERT_OK(WriteSimpleTestRow(
      tservers[0], tablet_id_, kTestRowKey, kTestRowIntVal, "foo", MonoDelta::FromSeconds(10)));
  ASSERT_OK(WaitForServersToAgree(MonoDelta::FromSeconds(10), tablet_servers_, tablet_id_, 2));

  LOG(INFO) << "Stepping down leader " << tservers[0];
  // Step down and verify that leadership gracefully transitions to a new leader
  // despite failure detection being disabled.
  bool allow_graceful_leader_transfer = true;
  ASSERT_OK(LeaderStepDown(
      tservers[0], tablet_id_, nullptr, MonoDelta::FromSeconds(10),
      !allow_graceful_leader_transfer));
  TServerDetails* new_leader_ts = nullptr;
  ASSERT_OK(
      FindTabletLeader(tablet_servers_, tablet_id_, MonoDelta::FromSeconds(10), &new_leader_ts));
  ASSERT_TRUE(new_leader_ts != nullptr);
  LOG(INFO) << "Identified new leader " << new_leader_ts;

  // Verify that further leader stepdowns and writes against the original leader do not succeed.
  TabletServerErrorPB error;
  s = LeaderStepDown(
      tservers[0], tablet_id_, nullptr, MonoDelta::FromSeconds(10), !allow_graceful_leader_transfer,
      &error);
  ASSERT_TRUE(s.IsIllegalState()) << "TS #0 should not be leader anymore: " << s.ToString();
  ASSERT_EQ(TabletServerErrorPB::NOT_THE_LEADER, error.code()) << error.ShortDebugString();

  s = WriteSimpleTestRow(
      tservers[0], tablet_id_, kTestRowKey, kTestRowIntVal, "foo", MonoDelta::FromSeconds(10));
  ASSERT_TRUE(s.IsIllegalState()) << "TS #0 should not accept writes as follower: "
                                  << s.ToString();

  // Stepping down a leader with graceful transition disabled should
  // result in no leader being elected
  LOG(INFO) << "Stepping down leader " << new_leader_ts->uuid();
  allow_graceful_leader_transfer = false;
  ASSERT_OK(LeaderStepDown(
      new_leader_ts, tablet_id_, nullptr, MonoDelta::FromSeconds(10),
      !allow_graceful_leader_transfer));
  TServerDetails* final_leader_ts = nullptr;
  ASSERT_NOK(
      FindTabletLeader(tablet_servers_, tablet_id_, MonoDelta::FromSeconds(10), &final_leader_ts));
}

// Test for #350: sets the consensus RPC timeout to be long, and freezes both followers before
// asking the leader to step down. Prior to fixing #350, the step-down process would block
// until the pending requests timed out.
TEST_F(RaftConsensusITest, TestStepDownWithSlowFollower) {
  vector<string> ts_flags = {
    "--enable_leader_failure_detection=false",
    // Bump up the RPC timeout, so that we can verify that the stepdown responds
    // quickly even when an outbound request is hung.
    "--consensus_rpc_timeout_ms=15000",
    // Make heartbeats more often so we can detect dead tservers faster.
    "--raft_heartbeat_interval_ms=10",
    // Set it high enough so that the election rpcs don't time out.
    "--leader_failure_max_missed_heartbeat_periods=100"
  };
  vector<string> master_flags = {
    "--catalog_manager_wait_for_new_tablets_to_elect_leader=false",
    "--tserver_unresponsive_timeout_ms=5000"s,
    "--use_create_table_leader_hint=false"s,
  };
  BuildAndStart(ts_flags, master_flags);

  vector<TServerDetails *> tservers = TServerDetailsVector(tablet_servers_);
  ASSERT_OK(StartElection(tservers[0], tablet_id_, MonoDelta::FromSeconds(10)));
  ASSERT_OK(WaitUntilLeader(tservers[0], tablet_id_, MonoDelta::FromSeconds(10)));

  // Stop both followers.
  for (int i = 1; i < 3; i++) {
    ASSERT_OK(cluster_->tablet_server_by_uuid(tservers[i]->uuid())->Pause());
  }

  // Wait until the paused tservers have stopped heartbeating.
  ASSERT_OK(WaitUntilNumberOfAliveTServersEqual(
      1, cluster_->GetMasterProxy<master::MasterClusterProxy>(), MonoDelta::FromSeconds(20)));

  // Step down should respond quickly despite the hung requests.
  ASSERT_OK(LeaderStepDown(tservers[0], tablet_id_, nullptr, MonoDelta::FromSeconds(3)));
}

void RaftConsensusITest::AssertMajorityRequiredForElectionsAndWrites(
    const TabletServerMapUnowned& tablet_servers, const string& leader_uuid) {

  TServerDetails* initial_leader = FindOrDie(tablet_servers, leader_uuid);

  // Calculate number of servers to leave unpaused (minority).
  // This math is a little unintuitive but works for cluster sizes including 2 and 1.
  // Note: We assume all of these TSes are voters.
  auto config_size = tablet_servers.size();
  auto minority_to_retain = MajoritySize(config_size) - 1;

  // Only perform this part of the test if we have some servers to pause, else
  // the failure assertions will throw.
  if (config_size > 1) {
    // Pause enough replicas to prevent a majority.
    auto num_to_pause = config_size - minority_to_retain;
    LOG(INFO) << "Pausing " << num_to_pause << " tablet servers in config of size " << config_size;
    vector<string> paused_uuids;
    for (const auto& entry : tablet_servers) {
      if (paused_uuids.size() == num_to_pause) {
        continue;
      }
      const string& replica_uuid = entry.first;
      if (replica_uuid == leader_uuid) {
        // Always leave this one alone.
        continue;
      }
      ExternalTabletServer* replica_ts = cluster_->tablet_server_by_uuid(replica_uuid);
      ASSERT_OK(replica_ts->Pause());
      paused_uuids.push_back(replica_uuid);
    }

    // Ensure writes timeout while only a minority is alive.
    Status s = WriteSimpleTestRow(initial_leader, tablet_id_,
                                  kTestRowKey, kTestRowIntVal, "foo",
                                  MonoDelta::FromMilliseconds(100));
    ASSERT_TRUE(s.IsTimedOut()) << s.ToString();

    // Step down. Disable graceful transition to avoid other voters are elected as leader.
    ASSERT_OK(LeaderStepDown(initial_leader,
                             tablet_id_,
                             nullptr,
                             MonoDelta::FromSeconds(10),
                             /* disable_graceful_transition = */ true));

    // Assert that elections time out without a live majority.
    // We specify a very short timeout here to keep the tests fast.
    ASSERT_OK(StartElection(initial_leader, tablet_id_, MonoDelta::FromSeconds(10)));
    s = WaitUntilLeader(initial_leader, tablet_id_, MonoDelta::FromMilliseconds(100));
    ASSERT_TRUE(s.IsTimedOut()) << s.ToString();
    LOG(INFO) << "Expected timeout encountered on election with weakened config: " << s.ToString();

    // Resume the paused servers.
    LOG(INFO) << "Resuming " << num_to_pause << " tablet servers in config of size " << config_size;
    for (const string& replica_uuid : paused_uuids) {
      ExternalTabletServer* replica_ts = cluster_->tablet_server_by_uuid(replica_uuid);
      ASSERT_OK(replica_ts->Resume());
    }
  }

  ASSERT_OK(WaitForServersToAgree(MonoDelta::FromSeconds(20), tablet_servers, tablet_id_, 1));

  // Now an election should succeed.
  ASSERT_OK(StartElection(initial_leader, tablet_id_, MonoDelta::FromSeconds(10)));
  ASSERT_OK(WaitUntilLeader(initial_leader, tablet_id_, MonoDelta::FromSeconds(10)));
  LOG(INFO) << "Successful election with full config of size " << config_size;

  // And a write should also succeed.
  ASSERT_OK(WriteSimpleTestRow(initial_leader, tablet_id_,
                               kTestRowKey, kTestRowIntVal, Format("qsz=$0", config_size),
                               MonoDelta::FromSeconds(10)));
}

// Return the replicas of the specified 'tablet_id', as seen by the Master.
Status RaftConsensusITest::GetTabletLocations(const string& tablet_id, const MonoDelta& timeout,
                                              master::TabletLocationsPB* tablet_locations) {
  RpcController rpc;
  rpc.set_timeout(timeout);
  GetTabletLocationsRequestPB req;
  *req.add_tablet_ids() = tablet_id;
  GetTabletLocationsResponsePB resp;
  RETURN_NOT_OK(cluster_->GetMasterProxy<master::MasterClientProxy>().GetTabletLocations(
      req, &resp, &rpc));
  if (resp.has_error()) {
    return StatusFromPB(resp.error().status());
  }
  if (resp.errors_size() > 0) {
    CHECK_EQ(1, resp.errors_size()) << resp.ShortDebugString();
    CHECK_EQ(tablet_id, resp.errors(0).tablet_id()) << resp.ShortDebugString();
    return StatusFromPB(resp.errors(0).status());
  }
  CHECK_EQ(1, resp.tablet_locations_size()) << resp.ShortDebugString();
  *tablet_locations = resp.tablet_locations(0);
  return Status::OK();
}

void RaftConsensusITest::WaitForReplicasReportedToMaster(
    int num_replicas, const string& tablet_id,
    const MonoDelta& timeout,
    WaitForLeader wait_for_leader,
    bool* has_leader,
    master::TabletLocationsPB* tablet_locations) {
  MonoTime deadline(MonoTime::Now());
  deadline.AddDelta(timeout);
  while (true) {
    ASSERT_OK(GetTabletLocations(tablet_id, timeout, tablet_locations));
    *has_leader = false;
    if (tablet_locations->replicas_size() == num_replicas) {
      for (const master::TabletLocationsPB_ReplicaPB& replica :
                    tablet_locations->replicas()) {
        if (replica.role() == PeerRole::LEADER) {
          *has_leader = true;
        }
      }
      if (wait_for_leader == NO_WAIT_FOR_LEADER ||
          (wait_for_leader == WAIT_FOR_LEADER && *has_leader)) {
        break;
      }
    }
    if (deadline.ComesBefore(MonoTime::Now())) break;
    SleepFor(MonoDelta::FromMilliseconds(20));
  }
  ASSERT_EQ(num_replicas, tablet_locations->replicas_size()) << tablet_locations->DebugString();
  if (wait_for_leader == WAIT_FOR_LEADER) {
    ASSERT_TRUE(*has_leader) << tablet_locations->DebugString();
  }
}

// Basic tests of adding and removing servers from a configuration.
TEST_F(RaftConsensusITest, TestAddRemoveVoter) {
  TestAddRemoveServer(PeerMemberType::PRE_VOTER);
}

TEST_F(RaftConsensusITest, TestAddRemoveObserver) {
  TestAddRemoveServer(PeerMemberType::PRE_OBSERVER);
}

// Regression test for KUDU-1169: a crash when a Config Change operation is replaced
// by a later leader.
TEST_F(RaftConsensusITest, TestReplaceChangeConfigOperation) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_num_tablet_servers) = 3;
  vector<string> ts_flags = { "--enable_leader_failure_detection=false"s };
  vector<string> master_flags = {
    "--catalog_manager_wait_for_new_tablets_to_elect_leader=false"s,
    "--use_create_table_leader_hint=false"s,
  };
  ASSERT_NO_FATALS(BuildAndStart(ts_flags, master_flags));

  vector<TServerDetails*> tservers = TServerDetailsVector(tablet_servers_);
  ASSERT_EQ(FLAGS_num_tablet_servers, tservers.size());

  TServerDetails* leader_tserver = tservers[0];
  LOG(INFO) << "Elect server 0 (" << leader_tserver->uuid()
            << ") as leader and wait for log index 1 to propagate to all servers.";

  auto original_followers = CreateTabletServerMapUnowned(tablet_servers_);
  ASSERT_EQ(1, original_followers.erase(leader_tserver->uuid()));

  const MonoDelta timeout = MonoDelta::FromSeconds(10);
  ASSERT_OK(StartElection(leader_tserver, tablet_id_, timeout));
  ASSERT_OK(WaitForServersToAgree(timeout, tablet_servers_, tablet_id_, 1));
  ASSERT_OK(WaitUntilCommittedOpIdIndexIs(1, leader_tserver, tablet_id_, timeout));

  LOG(INFO) << "Shut down servers 1 and 2, so that server 0 can't replicate anything.";
  cluster_->tablet_server_by_uuid(tservers[1]->uuid())->Shutdown();
  cluster_->tablet_server_by_uuid(tservers[2]->uuid())->Shutdown();

  LOG(INFO) << "Now try to replicate a ChangeConfig operation. This should get stuck and time out";
  LOG(INFO) << "because the server can't replicate any operations.";
  TabletServerErrorPB::Code error_code;
  Status s = RemoveServer(leader_tserver, tablet_id_, tservers[1],
                          -1, MonoDelta::FromSeconds(1),
                          &error_code, false /* retry */);
  ASSERT_TRUE(s.IsTimedOut());

  LOG(INFO) << "Pause the leader, and restart the other servers.";
  ASSERT_OK(cluster_->tablet_server_by_uuid(tservers[0]->uuid())->Pause());
  ASSERT_OK(cluster_->tablet_server_by_uuid(tservers[1]->uuid())->Restart());
  ASSERT_OK(cluster_->tablet_server_by_uuid(tservers[2]->uuid())->Restart());

  ASSERT_OK(WaitForServersToAgree(MonoDelta::FromSeconds(10), original_followers, tablet_id_, 1));

  LOG(INFO) << "Elect one of the other servers: " << tservers[1]->uuid();
  ASSERT_OK(StartElection(tservers[1], tablet_id_, MonoDelta::FromSeconds(10)));
  ASSERT_OK(WaitForServersToAgree(MonoDelta::FromSeconds(10), original_followers, tablet_id_, 2));

  LOG(INFO) << "Resume the original leader. Its change-config operation will now be aborted "
               "since it was never replicated to the majority, and the new leader will have "
               "replaced the operation.";
  ASSERT_OK(cluster_->tablet_server_by_uuid(tservers[0]->uuid())->Resume());

  LOG(INFO) << "Insert some data and verify that it propagates to all servers.";
  ASSERT_NO_FATALS(InsertTestRowsRemoteThread(0, 10, 1, vector<CountDownLatch*>()));
  ASSERT_ALL_REPLICAS_AGREE(10);
}

// Test the atomic CAS arguments to ChangeConfig() add server and remove server.
TEST_F(RaftConsensusITest, TestAtomicAddRemoveServer) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_num_tablet_servers) = 3;
  vector<string> ts_flags = { "--enable_leader_failure_detection=false" };
  vector<string> master_flags = {
    "--catalog_manager_wait_for_new_tablets_to_elect_leader=false"s,
    "--use_create_table_leader_hint=false"s,
  };
  ASSERT_NO_FATALS(BuildAndStart(ts_flags, master_flags));

  vector<TServerDetails*> tservers = TServerDetailsVector(tablet_servers_);
  ASSERT_EQ(FLAGS_num_tablet_servers, tservers.size());

  // Elect server 0 as leader and wait for log index 1 to propagate to all servers.
  TServerDetails* leader_tserver = tservers[0];
  const MonoDelta timeout = MonoDelta::FromSeconds(10);
  ASSERT_OK(StartElection(leader_tserver, tablet_id_, timeout));
  ASSERT_OK(WaitForServersToAgree(timeout, tablet_servers_, tablet_id_, 1));
  ASSERT_OK(WaitUntilCommittedOpIdIndexIs(1, leader_tserver, tablet_id_, timeout));
  int64_t cur_log_index = 1;

  auto active_tablet_servers = CreateTabletServerMapUnowned(tablet_servers_);

  TServerDetails* follower_ts = tservers[2];

  // Initial committed config should have opid_index == -1.
  // Server should reject request to change config from opid other than this.
  int64_t invalid_committed_opid_index = 7;
  TabletServerErrorPB::Code error_code;
  Status s = RemoveServer(leader_tserver, tablet_id_, follower_ts,
                          invalid_committed_opid_index, MonoDelta::FromSeconds(10),
                          &error_code, false /* retry */);
  ASSERT_EQ(TabletServerErrorPB::CAS_FAILED, error_code);
  ASSERT_STR_CONTAINS(s.ToString(), "of 7 but the committed config has opid_index of -1");

  // Specifying the correct committed opid index should work.
  int64_t committed_opid_index = -1;
  ASSERT_OK(RemoveServer(leader_tserver, tablet_id_, follower_ts,
                         committed_opid_index, MonoDelta::FromSeconds(10)));

  ASSERT_EQ(1, active_tablet_servers.erase(follower_ts->uuid()));
  ASSERT_OK(WaitForServersToAgree(MonoDelta::FromSeconds(10),
                                  active_tablet_servers, tablet_id_, ++cur_log_index));

  // Now, add the server back. Again, specifying something other than the
  // latest committed_opid_index should fail.
  invalid_committed_opid_index = -1;  // The old one is no longer valid.
  s = AddServer(leader_tserver, tablet_id_, follower_ts, PeerMemberType::VOTER,
                invalid_committed_opid_index, MonoDelta::FromSeconds(10),
                &error_code, false /* retry */);
  ASSERT_EQ(TabletServerErrorPB::CAS_FAILED, error_code);
  ASSERT_STR_CONTAINS(s.ToString(), "of -1 but the committed config has opid_index of 2");

  // Specifying the correct committed opid index should work.
  // The previous config change op is the latest entry in the log.
  committed_opid_index = cur_log_index;
  ASSERT_OK(AddServer(leader_tserver, tablet_id_, follower_ts, PeerMemberType::PRE_VOTER,
                      committed_opid_index, MonoDelta::FromSeconds(10)));

  InsertOrDie(&active_tablet_servers, follower_ts->uuid(), follower_ts);
  ASSERT_OK(WaitForServersToAgree(MonoDelta::FromSeconds(10),
                                  active_tablet_servers, tablet_id_, ++cur_log_index));
}

// Ensure that we can elect a server that is in the "pending" configuration.  This is required by
// the Raft protocol. See Diego Ongaro's PhD thesis, section 4.1, where it states that "it is the
// caller's configuration that is used in reaching consensus, both for voting and for log
// replication".
//
// This test also tests the case where a node comes back from the dead to a leader that was not in
// its configuration when it died. That should also work, i.e.  the revived node should accept
// writes from the new leader.
TEST_F(RaftConsensusITest, TestElectPendingVoter) {
  // Test plan:
  //  1. Disable failure detection to avoid non-deterministic behavior.
  //  2. Start with a configuration size of 5, all servers synced.
  //  3. Remove one server from the configuration, wait until committed.
  //  4. Pause the 3 remaining non-leaders (SIGSTOP).
  //  5. Run a config change to add back the previously-removed server.
  //     Ensure that, while the op cannot be committed yet due to lack of a
  //     majority in the new config (only 2 out of 5 servers are alive), the op
  //     has been replicated to both the local leader and the new member.
  //  6. Force the existing leader to step down.
  //  7. Resume one of the paused nodes so that a majority (of the 5-node
  //     configuration, but not the original 4-node configuration) will be available.
  //  8. Start a leader election on the new (pending) node. It should win.
  //  9. Unpause the two remaining stopped nodes.
  // 10. Wait for all nodes to sync to the new leader's log.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_num_tablet_servers) = 5;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_num_replicas) = 5;
  vector<string> ts_flags = {
    "--enable_leader_failure_detection=false"s,
    "--TEST_delay_end_rbs_session_ms=10000"s,
  };
  vector<string> master_flags = {
    "--catalog_manager_wait_for_new_tablets_to_elect_leader=false"s,
    "--replication_factor=5"s,
    "--use_create_table_leader_hint=false"s,
  };
  ASSERT_NO_FATALS(BuildAndStart(ts_flags, master_flags));

  vector<TServerDetails*> tservers = TServerDetailsVector(tablet_servers_);
  ASSERT_EQ(FLAGS_num_tablet_servers, tservers.size());

  // Elect server 0 as leader and wait for log index 1 to propagate to all servers.
  TServerDetails* initial_leader = tservers[0];
  const MonoDelta timeout = MonoDelta::FromSeconds(10);
  ASSERT_OK(StartElection(initial_leader, tablet_id_, timeout));
  ASSERT_OK(WaitForServersToAgree(timeout, tablet_servers_, tablet_id_, 1));
  ASSERT_OK(WaitUntilCommittedOpIdIndexIs(1, initial_leader, tablet_id_, timeout));

  // The server we will remove and then bring back.
  TServerDetails* final_leader = tservers[4];

  // Kill the master, so we can change the config without interference.
  cluster_->master()->Shutdown();

  // Now remove server 4 from the configuration.
  auto active_tablet_servers = CreateTabletServerMapUnowned(tablet_servers_);
  LOG(INFO) << "Removing tserver with uuid " << final_leader->uuid();
  ASSERT_OK(RemoveServer(
      initial_leader, tablet_id_, final_leader, std::nullopt, MonoDelta::FromSeconds(10)));
  ASSERT_EQ(1, active_tablet_servers.erase(final_leader->uuid()));
  int64_t cur_log_index = 2;
  ASSERT_OK(WaitForServersToAgree(
      MonoDelta::FromSeconds(10), active_tablet_servers, tablet_id_, cur_log_index));
  ASSERT_OK(WaitUntilCommittedOpIdIndexIs(cur_log_index, initial_leader, tablet_id_, timeout));

  ASSERT_OK(DeleteTablet(
      final_leader, tablet_id_, tablet::TABLET_DATA_TOMBSTONED, std::nullopt,
      MonoDelta::FromSeconds(30)));

  // Now add server 4 back as a learner to the peers.
  LOG(INFO) << "Adding back Peer " << final_leader->uuid() << " and expecting timeout...";
  ASSERT_OK(AddServer(
      initial_leader, tablet_id_, final_leader, PeerMemberType::PRE_VOTER, std::nullopt,
      MonoDelta::FromSeconds(10)));

  // Pause tablet servers 1 through 3, so they won't see the operation to change server 4 from
  // learner to voter which will happen automatically once remote bootstrap for server 4 is
  // completed.
  LOG(INFO) << "Pausing 3 replicas...";
  for (int i = 1; i <= 3; i++) {
    ExternalTabletServer* replica_ts = cluster_->tablet_server_by_uuid(tservers[i]->uuid());
    ASSERT_OK(replica_ts->Pause());
  }

  // Reset to the unpaused servers.
  active_tablet_servers = CreateTabletServerMapUnowned(tablet_servers_);
  for (int i = 1; i <= 3; i++) {
    ASSERT_EQ(1, active_tablet_servers.erase(tservers[i]->uuid()));
  }

  // Adding a server will cause two calls to ChangeConfig. One to add the server as a learner,
  // and another one to change its role to voter.
  ++cur_log_index;

  // Only wait for TS 0 and 4 to agree that the new change config op (CHANGE_ROLE for server 4,
  // which will be automatically sent by the leader once remote bootstrap has completed) has been
  // replicated.
  ASSERT_OK(WaitForServersToAgree(MonoDelta::FromSeconds(60),
                                  active_tablet_servers, tablet_id_, ++cur_log_index));

  // Now that TS 4 is electable (and pending), have TS 0 step down.
  LOG(INFO) << "Forcing Peer " << initial_leader->uuid() << " to step down...";
  Status status = LeaderStepDown(initial_leader, tablet_id_, nullptr, MonoDelta::FromSeconds(10));
  // We allow illegal state for now as the leader step down does not succeed in this case when it
  // has a pending config. Peer 4 will get elected though as it has new term and others
  // in quorum to vote.
  if (!status.IsIllegalState()) {
    ASSERT_OK(status);
  } else {
    LOG(INFO) << "Resuming Peer " << tservers[2]->uuid() << " as leader did not step down...";
    ASSERT_OK(cluster_->tablet_server_by_uuid(tservers[2]->uuid())->Resume());
    InsertOrDie(&active_tablet_servers, tservers[2]->uuid(), tservers[2]);
  }
  // Resume TS 1 so we have a majority of 3 to elect a new leader.
  LOG(INFO) << "Resuming Peer " << tservers[1]->uuid() << " ...";
  ASSERT_OK(cluster_->tablet_server_by_uuid(tservers[1]->uuid())->Resume());
  InsertOrDie(&active_tablet_servers, tservers[1]->uuid(), tservers[1]);

  // Now try to get TS 4 elected. It should succeed and push a NO_OP.
  LOG(INFO) << "Trying to elect Peer " << tservers[4]->uuid() << " ...";
  ASSERT_OK(StartElection(final_leader, tablet_id_, MonoDelta::FromSeconds(10)));
  ASSERT_OK(WaitForServersToAgree(MonoDelta::FromSeconds(10),
                                  active_tablet_servers, tablet_id_, ++cur_log_index));

  // Resume the remaining paused nodes.
  LOG(INFO) << "Resuming remaining nodes...";
  ASSERT_OK(cluster_->tablet_server_by_uuid(tservers[2]->uuid())->Resume());
  ASSERT_OK(cluster_->tablet_server_by_uuid(tservers[3]->uuid())->Resume());
  active_tablet_servers = CreateTabletServerMapUnowned(tablet_servers_);

  // Wait until the leader is sure that the old leader's lease is over.
  ASSERT_OK(WaitUntilLeader(final_leader, tablet_id_,
      MonoDelta::FromMilliseconds(FLAGS_leader_lease_duration_ms)));

  // Do one last operation on the new leader: an insert.
  ASSERT_OK(WriteSimpleTestRow(final_leader, tablet_id_,
                               kTestRowKey, kTestRowIntVal, "Ob-La-Di, Ob-La-Da",
                               MonoDelta::FromSeconds(10)));

  // Wait for all servers to replicate everything up through the last write op.
  ASSERT_OK(WaitForServersToAgree(MonoDelta::FromSeconds(10),
                                  active_tablet_servers, tablet_id_, ++cur_log_index));
}

// Writes test rows in ascending order to a single tablet server.
// Essentially a poor-man's version of TestWorkload that only operates on a
// single tablet. Does not batch, does not tolerate timeouts, and does not
// interact with the Master. 'rows_inserted' is used to determine row id and is
// incremented prior to each successful insert. Since a write failure results in
// a crash, as long as there is no crash then 'rows_inserted' will have a
// correct count at the end of the run.
// Crashes on any failure, so 'write_timeout' should be high.
void DoWriteTestRows(const TServerDetails* leader_tserver,
                     const string& tablet_id,
                     const MonoDelta& write_timeout,
                     std::atomic<int32_t>* rows_inserted,
                     std::atomic<int32_t>* row_key,
                     const std::atomic<bool>* finish) {
  while (!finish->load()) {
    int cur_row_key = ++*row_key;
    Status write_status = WriteSimpleTestRow(
        leader_tserver, tablet_id, cur_row_key, cur_row_key,
        Format("key=$0", cur_row_key), write_timeout);
    if (!write_status.IsLeaderHasNoLease() &&
        !write_status.IsLeaderNotReadyToServe()) {
      // Temporary failures to write because of not having a valid leader lease are OK. We don't
      // increment the number of rows inserted in that case.
      CHECK_OK(write_status);
      ++*rows_inserted;
    }
  }
}

// Test that config change works while running a workload.
TEST_F(RaftConsensusITest, TestConfigChangeUnderLoad) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_num_tablet_servers) = 3;
  vector<string> ts_flags = { "--enable_leader_failure_detection=false" };
  vector<string> master_flags = {
    "--catalog_manager_wait_for_new_tablets_to_elect_leader=false"s,
    "--use_create_table_leader_hint=false"s,
  };
  ASSERT_NO_FATALS(BuildAndStart(ts_flags, master_flags));

  vector<TServerDetails*> tservers = TServerDetailsVector(tablet_servers_);
  ASSERT_EQ(FLAGS_num_tablet_servers, tservers.size());

  // Elect server 0 as leader and wait for log index 1 to propagate to all servers.
  TServerDetails* leader_tserver = tservers[0];
  MonoDelta timeout = MonoDelta::FromSeconds(10);
  ASSERT_OK(StartElection(leader_tserver, tablet_id_, timeout));
  ASSERT_OK(WaitForServersToAgree(timeout, tablet_servers_, tablet_id_, 1));
  ASSERT_OK(WaitUntilCommittedOpIdIndexIs(1, leader_tserver, tablet_id_, timeout));

  auto active_tablet_servers = CreateTabletServerMapUnowned(tablet_servers_);

  // Start a write workload.
  LOG(INFO) << "Starting write workload...";
  std::atomic<int32_t> rows_inserted(0);
  std::atomic<int32_t> row_key(0);
  {
    std::atomic<bool> finish(false);
    vector<scoped_refptr<Thread> > threads;
    auto se = ScopeExit([&threads, &finish] {
      LOG(INFO) << "Joining writer threads...";
      finish = true;
      for (const scoped_refptr<Thread> &thread : threads) {
        ASSERT_OK(ThreadJoiner(thread.get()).Join());
      }
    });

    int num_threads = FLAGS_num_client_threads;
    for (int i = 0; i < num_threads; i++) {
      scoped_refptr<Thread> thread;
      ASSERT_OK(Thread::Create(CURRENT_TEST_NAME(), Format("row-writer-$0", i),
          &DoWriteTestRows,
          leader_tserver,
          tablet_id_,
          MonoDelta::FromSeconds(10),
          &rows_inserted,
          &row_key,
          &finish,
          &thread));
      threads.push_back(thread);
    }

    LOG(INFO) << "Removing servers...";
    // Go from 3 tablet servers down to 1 in the configuration.
    vector<int> remove_list = {2, 1};
    for (int to_remove_idx : remove_list) {
      auto num_servers = active_tablet_servers.size();
      LOG(INFO) << "Remove: Going from " << num_servers << " to " << num_servers - 1 << " replicas";

      TServerDetails* tserver_to_remove = tservers[to_remove_idx];
      LOG(INFO) << "Removing tserver with uuid " << tserver_to_remove->uuid();
      ASSERT_OK(RemoveServer(leader_tserver, tablet_id_, tserver_to_remove, std::nullopt,
          MonoDelta::FromSeconds(10)));
      ASSERT_EQ(1, active_tablet_servers.erase(tserver_to_remove->uuid()));
      ASSERT_OK(WaitUntilCommittedConfigNumVotersIs(active_tablet_servers.size(),
          leader_tserver, tablet_id_,
          MonoDelta::FromSeconds(10)));
    }

    LOG(INFO) << "Adding servers...";
    // Add the tablet servers back, in reverse order, going from 1 to 3 servers in the
    // configuration.
    vector<int> add_list = {1, 2};
    for (int to_add_idx : add_list) {
      auto num_servers = active_tablet_servers.size();
      LOG(INFO) << "Add: Going from " << num_servers << " to " << num_servers + 1 << " replicas";

      TServerDetails* tserver_to_add = tservers[to_add_idx];
      LOG(INFO) << "Adding tserver with uuid " << tserver_to_add->uuid();
      ASSERT_OK(AddServer(
          leader_tserver, tablet_id_, tserver_to_add, PeerMemberType::PRE_VOTER, std::nullopt,
          MonoDelta::FromSeconds(10)));
      InsertOrDie(&active_tablet_servers, tserver_to_add->uuid(), tserver_to_add);
      ASSERT_OK(WaitUntilCommittedConfigNumVotersIs(active_tablet_servers.size(),
          leader_tserver, tablet_id_,
          15s * kTimeMultiplier));
    }
  }

  LOG(INFO) << "Waiting for replicas to agree... (rows_inserted=" << rows_inserted
            << ", unique row keys used: " << row_key << ")";
  // Wait for all servers to replicate everything up through the last write op.
  // Since we don't batch, there should be at least # rows inserted log entries,
  // plus the initial leader's no-op, plus 2 for the removed servers, plus 2 for
  // the added servers for a total of 5.
  int min_log_index = rows_inserted + 5;
  ASSERT_OK(WaitForServersToAgree(MonoDelta::FromSeconds(10),
                                  active_tablet_servers, tablet_id_,
                                  min_log_index));

  LOG(INFO) << "Number of rows inserted: " << rows_inserted.load();
  ASSERT_ALL_REPLICAS_AGREE(rows_inserted.load());
}

TEST_F(RaftConsensusITest, TestMasterNotifiedOnConfigChange) {
  MonoDelta timeout = MonoDelta::FromSeconds(30);
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_num_tablet_servers) = 3;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_num_replicas) = 2;
  vector<string> ts_flags;
  vector<string> master_flags;
  master_flags.push_back("--replication_factor=2");
  ASSERT_NO_FATALS(BuildAndStart(ts_flags, master_flags));

  LOG(INFO) << "Finding tablet leader and waiting for things to start...";
  string tablet_id = tablet_replicas_.begin()->first;

  // Determine the list of tablet servers currently in the config.
  TabletServerMapUnowned active_tablet_servers;
  for (itest::TabletReplicaMap::const_iterator iter = tablet_replicas_.find(tablet_id);
       iter != tablet_replicas_.end(); ++iter) {
    InsertOrDie(&active_tablet_servers, iter->second->uuid(), iter->second);
  }

  // Determine the server to add to the config.
  string uuid_to_add;
  for (const TabletServerMap::value_type& entry : tablet_servers_) {
    if (!ContainsKey(active_tablet_servers, entry.second->uuid())) {
      uuid_to_add = entry.second->uuid();
    }
  }
  ASSERT_FALSE(uuid_to_add.empty());

  // Get a baseline config reported to the master.
  LOG(INFO) << "Waiting for Master to see the current replicas...";
  master::TabletLocationsPB tablet_locations;
  bool has_leader;
  ASSERT_NO_FATALS(WaitForReplicasReportedToMaster(2, tablet_id, timeout, WAIT_FOR_LEADER,
                                            &has_leader, &tablet_locations));
  LOG(INFO) << "Tablet locations:\n" << tablet_locations.DebugString();

  // Wait for initial NO_OP to be committed by the leader.
  TServerDetails* leader_ts;
  ASSERT_OK(FindTabletLeader(tablet_servers_, tablet_id, timeout, &leader_ts));
  int64_t expected_index = 0;
  ASSERT_OK(WaitForServersToAgree(timeout, active_tablet_servers, tablet_id, 1, &expected_index));
  ASSERT_OK(WaitUntilCommittedOpIdIndexIs(expected_index, leader_ts, tablet_id, timeout));
  expected_index += 2;  // Adding a new peer generates two ChangeConfig requests.

  // Change the config.
  TServerDetails* tserver_to_add = tablet_servers_[uuid_to_add].get();
  LOG(INFO) << "Adding tserver with uuid " << tserver_to_add->uuid();
  ASSERT_OK(AddServer(
      leader_ts, tablet_id_, tserver_to_add, PeerMemberType::PRE_VOTER, std::nullopt, timeout));
  ASSERT_OK(WaitForServersToAgree(timeout, tablet_servers_, tablet_id_, expected_index));
  ++expected_index;

  // Wait for the master to be notified of the config change.
  // It should continue to have the same leader, even without waiting.
  LOG(INFO) << "Waiting for Master to see config change...";
  ASSERT_NO_FATALS(WaitForReplicasReportedToMaster(
      3, tablet_id, timeout, NO_WAIT_FOR_LEADER, &has_leader, &tablet_locations));
  ASSERT_TRUE(has_leader) << tablet_locations.DebugString();
  LOG(INFO) << "Tablet locations:\n" << tablet_locations.DebugString();

  // Change the config again.
  LOG(INFO) << "Removing tserver with uuid " << tserver_to_add->uuid();
  ASSERT_OK(RemoveServer(leader_ts, tablet_id_, tserver_to_add, std::nullopt, timeout));
  active_tablet_servers = CreateTabletServerMapUnowned(tablet_servers_);
  ASSERT_EQ(1, active_tablet_servers.erase(tserver_to_add->uuid()));
  ASSERT_OK(WaitForServersToAgree(timeout, active_tablet_servers, tablet_id_, expected_index));

  // Wait for the master to be notified of the removal.
  LOG(INFO) << "Waiting for Master to see config change...";
  ASSERT_NO_FATALS(WaitForReplicasReportedToMaster(2, tablet_id, timeout, NO_WAIT_FOR_LEADER,
                                            &has_leader, &tablet_locations));
  ASSERT_TRUE(has_leader) << tablet_locations.DebugString();
  LOG(INFO) << "Tablet locations:\n" << tablet_locations.DebugString();
}

// Test that we can create (vivify) a new tablet via remote bootstrap.
TEST_F(RaftConsensusITest, TestAutoCreateReplica) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_num_tablet_servers) = 3;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_num_replicas) = 2;
  std::vector<std::string> ts_flags = {
    "--enable_leader_failure_detection=false",
    "--log_cache_size_limit_mb=1",
    "--log_segment_size_mb=1",
    "--log_async_preallocate_segments=false",
    "--maintenance_manager_polling_interval_ms=300",
    Format("--db_write_buffer_size=$0", 256_KB),
    "--remote_bootstrap_begin_session_timeout_ms=15000"
  };
  std::vector<std::string> master_flags = {
    "--catalog_manager_wait_for_new_tablets_to_elect_leader=false"s,
    "--replication_factor=2"s,
    "--use_create_table_leader_hint=false"s,
  };
  ASSERT_NO_FATALS(BuildAndStart(ts_flags, master_flags));

  // 50K is enough to cause flushes & log rolls.
  int num_rows_to_write = 50000;
  if (AllowSlowTests()) {
    num_rows_to_write = 150000;
  }
  num_rows_to_write = NonTsanVsTsan(num_rows_to_write, num_rows_to_write / 4);

  vector<TServerDetails*> tservers = TServerDetailsVector(tablet_servers_);
  ASSERT_EQ(FLAGS_num_tablet_servers, tservers.size());

  itest::TabletServerMapUnowned active_tablet_servers;
  auto iter = tablet_replicas_.find(tablet_id_);
  TServerDetails* leader = iter->second;
  TServerDetails* follower = (++iter)->second;
  InsertOrDie(&active_tablet_servers, leader->uuid(), leader);
  InsertOrDie(&active_tablet_servers, follower->uuid(), follower);

  TServerDetails* new_node = nullptr;
  for (TServerDetails* ts : tservers) {
    if (!ContainsKey(active_tablet_servers, ts->uuid())) {
      new_node = ts;
      break;
    }
  }
  ASSERT_TRUE(new_node != nullptr);

  // Elect the leader (still only a consensus config size of 2).
  ASSERT_OK(StartElection(leader, tablet_id_, MonoDelta::FromSeconds(10)));
  ASSERT_OK(WaitForServersToAgree(MonoDelta::FromSeconds(30), active_tablet_servers,
                                  tablet_id_, 1));

  TestYcqlWorkload workload(cluster_.get());
  workload.set_table_name(kTableName);
  workload.set_num_write_threads(10);
  workload.set_write_batch_size(100);
  workload.set_sequential_write(true);
  workload.Setup();

  LOG(INFO) << "Starting write workload...";
  workload.Start();

  while (true) {
    auto rows_inserted = workload.rows_inserted();
    if (rows_inserted >= num_rows_to_write) {
      break;
    }
    LOG(INFO) << "Only inserted " << rows_inserted << " rows so far, sleeping for 100ms";
    SleepFor(MonoDelta::FromMilliseconds(100));
  }

  LOG(INFO) << "Adding tserver with uuid " << new_node->uuid() << " as VOTER...";
  ASSERT_OK(AddServer(leader, tablet_id_, new_node, PeerMemberType::PRE_VOTER, std::nullopt,
                      MonoDelta::FromSeconds(10)));
  InsertOrDie(&active_tablet_servers, new_node->uuid(), new_node);
  ASSERT_OK(WaitUntilCommittedConfigNumVotersIs(
      active_tablet_servers.size(), leader, tablet_id_,
      MonoDelta::FromSeconds(NonTsanVsTsan(20, 60))));

  workload.StopAndJoin();
  auto num_batches = workload.batches_completed();

  LOG(INFO) << "Waiting for replicas to agree...";
  // Wait for all servers to replicate everything up through the last write op.
  // Since we don't batch, there should be at least # rows inserted log entries,
  // plus the initial leader's no-op, plus 1 for
  // the added replica for a total == #rows + 2.
  auto min_log_index = num_batches + 2;
  ASSERT_OK(WaitForServersToAgree(MonoDelta::FromSeconds(120),
                                  active_tablet_servers, tablet_id_,
                                  min_log_index));

  auto rows_inserted = workload.rows_inserted();
  LOG(INFO) << "Number of rows inserted: " << rows_inserted;
  ASSERT_ALL_REPLICAS_AGREE(rows_inserted);
}

TEST_F(RaftConsensusITest, TestMemoryRemainsConstantDespiteTwoDeadFollowers) {
  const int64_t kMinRejections = 100;
  const MonoDelta kMaxWaitTime = MonoDelta::FromSeconds(60);

  // Start the cluster with a low per-tablet transaction memory limit, so that
  // the test can complete faster.
  std::vector<std:: string> flags = {
      "--tablet_operation_memory_limit_mb=2"s
  };

  ASSERT_NO_FATALS(BuildAndStart(flags));

  // Kill both followers.
  TServerDetails* details;
  ASSERT_OK(GetLeaderReplicaWithRetries(tablet_id_, &details));
  int num_shutdown = 0;
  ssize_t leader_ts_idx = -1;
  for (size_t i = 0; i < cluster_->num_tablet_servers(); i++) {
    ExternalTabletServer* ts = cluster_->tablet_server(i);
    if (ts->instance_id().permanent_uuid() != details->uuid()) {
      ts->Shutdown();
      num_shutdown++;
    } else {
      leader_ts_idx = i;
    }
  }
  ASSERT_EQ(2, num_shutdown);
  ASSERT_NE(-1, leader_ts_idx);

  // Because the majority of the cluster is dead and because of this workload's
  // timeout behavior, more and more wedged transactions will accumulate in the
  // leader. To prevent memory usage from skyrocketing, the leader will
  // eventually reject new transactions. That's what we're testing for here.
  TestYcqlWorkload workload(cluster_.get());
  workload.set_table_name(kTableName);
  workload.set_timeout_allowed(true);
  workload.set_write_timeout_millis(50);
  workload.Setup();
  workload.Start();

  // Run until the former leader has rejected several transactions.
  MonoTime deadline = MonoTime::Now();
  deadline.AddDelta(kMaxWaitTime);
  while (true) {
    int64_t num_rejections = ASSERT_RESULT(cluster_->tablet_server(leader_ts_idx)->GetMetric<int64>(
        &METRIC_ENTITY_tablet,
        nullptr,
        &METRIC_not_leader_rejections,
        "value"));
    if (num_rejections >= kMinRejections) {
      break;
    } else if (deadline.ComesBefore(MonoTime::Now())) {
      FAIL() << "Ran for " << kMaxWaitTime.ToString() << ", deadline expired";
    }
    SleepFor(MonoDelta::FromMilliseconds(200));
  }
}

static void EnableLogLatency(server::GenericServiceProxy* proxy) {
  typedef unordered_map<string, string> FlagMap;
  FlagMap flags;
  InsertOrDie(&flags, "log_inject_latency", "true");
  InsertOrDie(&flags, "log_inject_latency_ms_mean", "1000");
  for (const FlagMap::value_type& e : flags) {
    SetFlagRequestPB req;
    SetFlagResponsePB resp;
    RpcController rpc;
    req.set_flag(e.first);
    req.set_value(e.second);
    ASSERT_OK(proxy->SetFlag(req, &resp, &rpc));
  }
}

// Check if hinted replica becomes leader.
TEST_F(RaftConsensusITest, HintedLeader) {
  vector<string> master_flags = {
      "--use_create_table_leader_hint=true"s,
      "--TEST_create_table_leader_hint_min_lexicographic=true"s,
  };

  ASSERT_NO_FATALS(BuildAndStart({}, master_flags));

  std::string init_leader_hint = "";
  for (const TabletServerMap::value_type& entry : tablet_servers_) {
    if (init_leader_hint == "" || init_leader_hint > entry.first) {
      init_leader_hint = entry.first;
    }
  }

  LOG(INFO) << "hinted replica = " << init_leader_hint;

  // Check that hinted replica became leader.
  TServerDetails* leader;
  ASSERT_OK(GetLeaderReplicaWithRetries(tablet_id_, &leader));
  ASSERT_EQ(init_leader_hint, leader->uuid());

  // Insert 3MB worth of data.
  const int kNumWrites = 1000;
  ASSERT_NO_FATALS(WriteOpsToLeader(kNumWrites, 3_KB));
  ASSERT_OK(WaitForServersToAgree(30s, tablet_servers_, tablet_id_,
                                  kNumWrites));

  // Check that no leadership change occurred.
  auto op_id = ASSERT_RESULT(GetLastOpIdForReplica(
      tablet_id_, leader, consensus::RECEIVED_OPID, 10s));
  ASSERT_EQ(op_id.term, 1);
}

// Run a regular workload with a leader that's writing to its WAL slowly.
TEST_F(RaftConsensusITest, TestSlowLeader) {
  if (!AllowSlowTests()) return;
  ASSERT_NO_FATALS(BuildAndStart(vector<string>()));

  TServerDetails* leader;
  ASSERT_OK(GetLeaderReplicaWithRetries(tablet_id_, &leader));
  ASSERT_NO_FATALS(EnableLogLatency(leader->generic_proxy.get()));

  TestYcqlWorkload workload(cluster_.get());
  workload.set_table_name(kTableName);
  workload.Setup();
  workload.Start();
  SleepFor(MonoDelta::FromSeconds(60));
}

// With nothing queued behind a write, the leader defers the commit-index-only UpdateConsensus, so
// followers learn the new commit index only once the deferral fires.
TEST_F(RaftConsensusITest, CommitIndexOnlyUpdateIsDeferred) {
  const MonoDelta kTimeout = 30s;
  constexpr int kDelayMs = 1000;
  ASSERT_NO_FATALS(BuildAndStart({
      "--raft_heartbeat_interval_ms=1500"s,
      Format("--raft_deferred_update_delay_ms=$0", kDelayMs)}));

  TServerDetails* leader = nullptr;
  ASSERT_OK(GetLeaderReplicaWithRetries(tablet_id_, &leader));
  // Start from a quiet tablet: with other ops still replicating, the commit index rides on them
  // and is not deferred.
  ASSERT_OK(WriteSimpleTestRow(leader, tablet_id_, 0, 0, "a", kTimeout));
  ASSERT_OK(WaitForServersToAgree(kTimeout, tablet_servers_, tablet_id_, /* minimum_index= */ 1));
  SleepFor(MonoDelta::FromMilliseconds(2 * kDelayMs));

  ASSERT_OK(WriteSimpleTestRow(leader, tablet_id_, 1, 1, "a", kTimeout));
  const auto committed = ASSERT_RESULT(GetLastOpIdForReplica(
      tablet_id_, leader, consensus::COMMITTED_OPID, kTimeout)).index;

  std::vector<TServerDetails*> followers;
  for (auto* ts : TServerDetailsVector(tablet_servers_)) {
    if (ts->uuid() != leader->uuid()) {
      followers.push_back(ts);
    }
  }
  // The follower whose ack formed the majority learns the commit index only through the deferral.
  // A follower that acks after the commit gets it right away through more_pending.
  int lagging_followers = 0;
  for (auto* follower : followers) {
    const auto follower_committed = ASSERT_RESULT(GetLastOpIdForReplica(
        tablet_id_, follower, consensus::COMMITTED_OPID, kTimeout)).index;
    if (follower_committed < committed) {
      ++lagging_followers;
    }
  }
  ASSERT_GE(lagging_followers, 1);

  ASSERT_OK(WaitFor([&]() -> Result<bool> {
    for (auto* follower : followers) {
      const auto follower_committed = VERIFY_RESULT(GetLastOpIdForReplica(
          tablet_id_, follower, consensus::COMMITTED_OPID, kTimeout)).index;
      if (follower_committed < committed) {
        return false;
      }
    }
    return true;
  }, 2ms * kDelayMs * kTimeMultiplier, "Followers learn the commit index"));
}

// A write that arrives while a commit-index-only update is deferred goes out immediately and
// carries the commit index itself; it must never wait for the deferral to fire.
TEST_F(RaftConsensusITest, WritesDoNotWaitForDeferredCommitIndexUpdate) {
  const MonoDelta kTimeout = 30s;
  constexpr int kDelayMs = 1000;
  constexpr int kNumWrites = 10;
  ASSERT_NO_FATALS(BuildAndStart({
      "--raft_heartbeat_interval_ms=1500"s,
      Format("--raft_deferred_update_delay_ms=$0", kDelayMs)}));

  TServerDetails* leader = nullptr;
  ASSERT_OK(GetLeaderReplicaWithRetries(tablet_id_, &leader));
  for (int i = 0; i != kNumWrites; ++i) {
    const auto start = MonoTime::Now();
    ASSERT_OK(WriteSimpleTestRow(leader, tablet_id_, i, i, "a", kTimeout));
    // Waiting on the deferral would cost kDelayMs.
    ASSERT_LT(MonoTime::Now() - start, MonoDelta::FromMilliseconds(kDelayMs)) << "write " << i;
  }
}

// Run a regular workload with one follower that's writing to its WAL slowly.
TEST_F(RaftConsensusITest, TestSlowFollower) {
  if (!AllowSlowTests()) return;
  ASSERT_NO_FATALS(BuildAndStart(vector<string>()));

  TServerDetails* leader;
  ASSERT_OK(GetLeaderReplicaWithRetries(tablet_id_, &leader));
  int num_reconfigured = 0;
  for (size_t i = 0; i < cluster_->num_tablet_servers(); i++) {
    ExternalTabletServer* ts = cluster_->tablet_server(i);
    if (ts->instance_id().permanent_uuid() != leader->uuid()) {
      TServerDetails* follower;
      follower = GetReplicaWithUuidOrNull(tablet_id_, ts->instance_id().permanent_uuid());
      ASSERT_TRUE(follower);
      ASSERT_NO_FATALS(EnableLogLatency(follower->generic_proxy.get()));
      num_reconfigured++;
      break;
    }
  }
  ASSERT_EQ(1, num_reconfigured);

  TestYcqlWorkload workload(cluster_.get());
  workload.set_table_name(kTableName);
  workload.Setup();
  workload.Start();
  SleepFor(MonoDelta::FromSeconds(60));
}

// Run a special workload that constantly updates a single row on a cluster
// where every replica is writing to its WAL slowly.
TEST_F(RaftConsensusITest, TestHammerOneRow) {
  if (!AllowSlowTests()) return;
  ASSERT_NO_FATALS(BuildAndStart(vector<string>()));

  for (size_t i = 0; i < cluster_->num_tablet_servers(); i++) {
    ExternalTabletServer* ts = cluster_->tablet_server(i);
    TServerDetails* follower;
    follower = GetReplicaWithUuidOrNull(tablet_id_, ts->instance_id().permanent_uuid());
    ASSERT_TRUE(follower);
    ASSERT_NO_FATALS(EnableLogLatency(follower->generic_proxy.get()));
  }

  TestYcqlWorkload workload(cluster_.get());
  workload.set_table_name(kTableName);
  workload.set_pathological_one_row_enabled(true);
  workload.set_num_write_threads(20);
  workload.Setup();
  workload.Start();
  SleepFor(MonoDelta::FromSeconds(60));
}

// Test that followers that fall behind the leader's log GC threshold are
// evicted from the config.
TEST_F(RaftConsensusITest, TestEvictAbandonedFollowers) {
  vector<string> ts_flags;
  AddFlagsForLogRolls(&ts_flags);  // For CauseFollowerToFallBehindLogGC().
  vector<string> master_flags;
  LOG(INFO) << __func__ << ": starting the cluster";
  ASSERT_NO_FATALS(BuildAndStart(ts_flags, master_flags));

  MonoDelta timeout = MonoDelta::FromSeconds(30);
  auto active_tablet_servers = CreateTabletServerMapUnowned(tablet_servers_);
  ASSERT_EQ(3, active_tablet_servers.size());

  string leader_uuid;
  int64_t orig_term;
  string follower_uuid;
  LOG(INFO) << __func__ << ": causing followers to fall behind";
  ASSERT_NO_FATALS(CauseFollowerToFallBehindLogGC(&leader_uuid, &orig_term, &follower_uuid));

  LOG(INFO) << __func__ << ": waiting for 2 voters in the committed config";
  // Wait for the abandoned follower to be evicted.
  ASSERT_OK(WaitUntilCommittedConfigNumVotersIs(2,
                                                tablet_servers_[leader_uuid].get(),
                                                tablet_id_,
                                                timeout));
  ASSERT_EQ(1, active_tablet_servers.erase(follower_uuid));
  LOG(INFO) << __func__ << ": waiting for servers to agree";
  ASSERT_OK(WaitForServersToAgree(timeout, active_tablet_servers, tablet_id_, 2));
}

// Test that followers that fall behind the leader's log GC threshold are
// evicted from the config.
TEST_F(RaftConsensusITest, TestMasterReplacesEvictedFollowers) {
  vector<string> extra_flags;
  AddFlagsForLogRolls(&extra_flags);  // For CauseFollowerToFallBehindLogGC().
  ASSERT_NO_FATALS(BuildAndStart(extra_flags, {"--enable_load_balancing=true"}));

  MonoDelta timeout = MonoDelta::FromSeconds(30);

  string leader_uuid;
  int64_t orig_term;
  string follower_uuid;
  ASSERT_NO_FATALS(CauseFollowerToFallBehindLogGC(&leader_uuid, &orig_term, &follower_uuid));

  // The follower will be evicted. Now wait for the master to cause it to be remotely bootstrapped.
  ASSERT_OK(WaitForServersToAgree(timeout, tablet_servers_, tablet_id_, 2));

  ClusterVerifier cluster_verifier(cluster_.get());
  ASSERT_NO_FATALS(cluster_verifier.CheckCluster());
  ASSERT_NO_FATALS(cluster_verifier.CheckRowCount(kTableName, ClusterVerifier::AT_LEAST, 1));
}

// Test that a ChangeConfig() request is rejected unless the leader has replicated one of its own
// log entries during the current term.  This is required for correctness of Raft config change. For
// details, see https://groups.google.com/forum/#!topic/raft-dev/t4xj6dJTP6E
TEST_F(RaftConsensusITest, TestChangeConfigRejectedUnlessNoopReplicated) {
  vector<string> ts_flags = { "--enable_leader_failure_detection=false" };
  vector<string> master_flags = {
    "--catalog_manager_wait_for_new_tablets_to_elect_leader=false"s,
    "--use_create_table_leader_hint=false"s,
  };
  ASSERT_NO_FATALS(BuildAndStart(ts_flags, master_flags));

  MonoDelta timeout = MonoDelta::FromSeconds(30);

  int kLeaderIndex = 0;
  TServerDetails* leader_ts = tablet_servers_[cluster_->tablet_server(kLeaderIndex)->uuid()].get();

  // Prevent followers from accepting UpdateConsensus requests from the leader, even though they
  // will vote. This will allow us to get the distributed system into a state where there is a valid
  // leader (based on winning an election) but that leader will be unable to commit any entries from
  // its own term, making it illegal to accept ChangeConfig() requests.
  for (int i = 1; i <= 2; i++) {
    ASSERT_OK(cluster_->SetFlag(cluster_->tablet_server(i),
              "TEST_follower_reject_update_consensus_requests", "true"));
  }

  // Elect the leader.
  ASSERT_OK(StartElection(leader_ts, tablet_id_, timeout));

  // We don't need to wait until the leader obtains a lease here. In fact, that will never happen,
  // because the followers are rejecting UpdateConsensus, and the leader needs to majority-replicate
  // a lease expiration that is in the future in order to establish a leader lease.
  ASSERT_OK(WaitUntilLeader(leader_ts, tablet_id_, timeout, LeaderLeaseCheckMode::DONT_NEED_LEASE));
  // Now attempt to do a config change. It should be rejected because there have not been any ops
  // (notably the initial NO_OP) from the leader's term that have been committed yet.
  Status s = itest::RemoveServer(
      leader_ts, tablet_id_, tablet_servers_[cluster_->tablet_server(1)->uuid()].get(),
      std::nullopt, timeout, nullptr /* error_code */, false /* retry */);
  ASSERT_TRUE(s.IsLeaderNotReadyToServe()) << s;
  ASSERT_STR_CONTAINS(s.message().ToBuffer(),
                      "Leader not yet replicated NoOp to be ready to serve requests");
}

TEST_F(RaftConsensusITest, TestChangeConfigBasedOnJepsen) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_num_tablet_servers) = 4;
  vector<string> ts_flags = { "--enable_leader_failure_detection=false",
                              "--TEST_log_change_config_every_n=3000" };
  vector<string> master_flags = {
    "--catalog_manager_wait_for_new_tablets_to_elect_leader=false"s,
    "--use_create_table_leader_hint=false"s,
  };
  ASSERT_NO_FATALS(BuildAndStart(ts_flags, master_flags));
  vector<TServerDetails*> tservers = TServerDetailsVector(tablet_servers_);
  ASSERT_EQ(FLAGS_num_tablet_servers, tservers.size());

  int leader_idx = -1;
  int new_node_idx = -1;
  for (int i = 0; i < 4; i++) {
    auto& uuid = cluster_->tablet_server(i)->uuid();
    if (nullptr == GetReplicaWithUuidOrNull(tablet_id_, uuid)) {
      new_node_idx = i;
      continue;
    } else if (leader_idx == -1) {
      leader_idx = i;
      continue;
    }
  }

  CHECK_NE(new_node_idx, -1) << "Could not find the node not having tablet_id_";

  TServerDetails* leader_ts = tablet_servers_[cluster_->tablet_server(leader_idx)->uuid()].get();
  MonoDelta timeout = MonoDelta::FromSeconds(30);
  ASSERT_OK(StartElection(leader_ts, tablet_id_, timeout));

  ASSERT_OK(WaitUntilLeader(leader_ts, tablet_id_, timeout, LeaderLeaseCheckMode::NEED_LEASE));

  vector<TServerDetails*> tservers_list(4);
  int ts_idx = 0;
  tservers_list[ts_idx++] = tablet_servers_[cluster_->tablet_server(leader_idx)->uuid()].get();
  for (int i = 0; i < 4; i++) {
    if (i == leader_idx || i == new_node_idx) {
      continue;
    }
    ASSERT_OK(cluster_->SetFlag(cluster_->tablet_server(i),
                                "TEST_follower_reject_update_consensus_requests", "true"));
    tservers_list[ts_idx++] = tablet_servers_[cluster_->tablet_server(i)->uuid()].get();
  }
  tservers_list[ts_idx++] = tablet_servers_[cluster_->tablet_server(new_node_idx)->uuid()].get();

  // Now attempt to do a config change. It should be rejected because there have not been any ops
  // (notably the initial NO_OP) from the leader's term that have been committed yet.
  Status s = itest::AddServer(
      leader_ts, tablet_id_, tablet_servers_[cluster_->tablet_server(new_node_idx)->uuid()].get(),
      PeerMemberType::PRE_VOTER, std::nullopt, timeout, nullptr /* error_code */,
      false /* retry */);
  LOG(INFO) << "Got status " << yb::ToString(s);
  const double kSleepDelaySec = 50;
  SleepFor(MonoDelta::FromSeconds(kSleepDelaySec));
  LOG(INFO) << "Done Sleeping";

  auto committed_op_ids = ASSERT_RESULT(GetLastOpIdForEachReplica(
      tablet_id_, tservers_list, consensus::OpIdType::COMMITTED_OPID, timeout));
  auto received_op_ids = ASSERT_RESULT(GetLastOpIdForEachReplica(
      tablet_id_, tservers_list, consensus::OpIdType::RECEIVED_OPID, timeout));

  for(int i = 0; i < 4; i++) {
    LOG(INFO) << "i = " << i << " Peer " << tservers_list[i]->uuid()
              << " Committed op id " << yb::ToString(committed_op_ids[i])
              << " Last received op id " << yb::ToString(received_op_ids[i]);
  }

  const OpId kLeaderCommittedOpId = committed_op_ids[0];
  int num_voters_who_received_committed_op_id = 0;
  for(int i = 0; i < 3; i++) {
     if (kLeaderCommittedOpId <= received_op_ids[i]) {
        num_voters_who_received_committed_op_id++;
     }
  }
  CHECK_GE(num_voters_who_received_committed_op_id, 2)
      << "At least 2 voters should have received the op id";
}

// Test that if for some reason none of the transactions can be prepared, that it will come back as
// an error in UpdateConsensus().
TEST_F(RaftConsensusITest, TestUpdateConsensusErrorNonePrepared) {
  const int kNumOps = 10;

  vector<string> ts_flags = {
    "--enable_leader_failure_detection=false",
  };
  vector<string> master_flags = {
    "--catalog_manager_wait_for_new_tablets_to_elect_leader=false"s,
    "--use_create_table_leader_hint=false"s,
  };
  ASSERT_NO_FATALS(BuildAndStart(ts_flags, master_flags));

  vector<TServerDetails*> tservers = TServerDetailsVector(tablet_servers_);
  ASSERT_EQ(3, tservers.size());

  // Shutdown the other servers so they don't get chatty.
  cluster_->tablet_server_by_uuid(tservers[1]->uuid())->Shutdown();
  cluster_->tablet_server_by_uuid(tservers[2]->uuid())->Shutdown();

  // Configure the first server to fail all on prepare.
  TServerDetails *replica_ts = tservers[0];
  ASSERT_OK(cluster_->SetFlag(cluster_->tablet_server_by_uuid(replica_ts->uuid()),
                "TEST_follower_fail_all_prepare", "true"));

  // Pretend to be the leader and send a request that should return an error.
  ThreadSafeArena arena;
  consensus::LWConsensusRequestPB req(&arena);
  consensus::LWConsensusResponsePB resp(&arena);
  RpcController rpc;
  req.ref_dest_uuid(replica_ts->uuid());
  req.ref_tablet_id(tablet_id_);
  req.ref_caller_uuid(tservers[2]->instance_id.permanent_uuid());
  req.set_caller_term(0);
  OpId(0, 0).ToPB(req.mutable_committed_op_id());
  OpId(0, 0).ToPB(req.mutable_preceding_id());
  for (int i = 0; i < kNumOps; i++) {
    AddOp(OpId(0, 1 + i), &req);
  }

  ASSERT_OK(replica_ts->consensus_proxy->UpdateConsensus(req, &resp, &rpc));
  LOG(INFO) << resp.ShortDebugString();
  ASSERT_TRUE(resp.status().has_error());
  ASSERT_EQ(consensus::ConsensusErrorPB::CANNOT_PREPARE, resp.status().error().code());
  ASSERT_STR_CONTAINS(resp.ShortDebugString(), "Could not prepare a single operation");
}

TEST_F(RaftConsensusITest, TestRemoveTserverSucceedsWhenVoterInTransition) {
  TestRemoveTserverSucceedsWhenServerInTransition(PeerMemberType::PRE_VOTER);
}

TEST_F(RaftConsensusITest, TestRemoveTserverSucceedsWhenObserverInTransition) {
  TestRemoveTserverSucceedsWhenServerInTransition(PeerMemberType::PRE_OBSERVER);
}

TEST_F(RaftConsensusITest, TestStepDownWhenVoterInTransition) {
  TestStepDownWhenServerInTransition(PeerMemberType::PRE_VOTER);
}

TEST_F(RaftConsensusITest, TestStepDownWhenObserverInTransition) {
  TestStepDownWhenServerInTransition(PeerMemberType::PRE_OBSERVER);
}

TEST_F(RaftConsensusITest, TestRemovePreObserverServerSucceeds) {
  TestRemoveTserverInTransitionSucceeds(PeerMemberType::PRE_OBSERVER);
}

TEST_F(RaftConsensusITest, TestRemovePreVoterServerSucceeds) {
  TestRemoveTserverInTransitionSucceeds(PeerMemberType::PRE_VOTER);
}

// A test scenario to verify that a disruptive server doesn't start needless
// elections in case if it takes a long time to replicate Raft transactions
// from leader to follower replicas (e.g., due to slowness in WAL IO ops).
TEST_F(RaftConsensusITest, DisruptiveServerAndSlowWAL) {
  const MonoDelta kTimeout = MonoDelta::FromSeconds(10);
  // Shorten the heartbeat interval for faster test run time.
  const auto kHeartbeatIntervalMs = 200;
  const auto kMaxMissedHeartbeatPeriods = 3;
  const vector<string> ts_flags {
    Format("--raft_heartbeat_interval_ms=$0", kHeartbeatIntervalMs),
    Format("--leader_failure_max_missed_heartbeat_periods=$0",
           kMaxMissedHeartbeatPeriods),
  };
  NO_FATALS(BuildAndStart(ts_flags));

  // Sanity check: this scenario assumes there are 3 tablet servers. The test
  // table is created with RF=FLAGS_num_replicas.
  ASSERT_EQ(3, FLAGS_num_replicas);
  ASSERT_EQ(3, tablet_servers_.size());

  // A convenience array to access each tablet server as TServerDetails.
  vector<TServerDetails*> tservers = TServerDetailsVector(tablet_servers_);
  ASSERT_EQ(cluster_->num_tablet_servers(), tservers.size());

  // The leadership might fluctuate before shutting down the third tablet
  // server, so ASSERT_EVENTUALLY() below is for those rare cases.
  //
  // However, after one of the tablet servers is shutdown, the leadership should
  // not fluctuate because:
  //   1) only two voters out of three are alive
  //   2) current leader should not be disturbed by any rogue votes -- that's
  //      the whole premise of this test scenario
  //
  // So, for this scenario the leadership can fluctuate only if significantly
  // delaying or dropping Raft heartbeats sent from leader to follower replicas.
  // However, minicluster components send heartbeats via the loopback interface,
  // so no real network layer that might significantly delay heartbeats
  // is involved. Also, the consensus RPC queues should not overflow
  // in this scenario because the number of consensus RPCs is relatively low.
  TServerDetails* leader_tserver = nullptr;
  TServerDetails* other_tserver = nullptr;
  TServerDetails* shutdown_tserver = nullptr;
  ASSERT_EVENTUALLY([&] {
    // This is a clean-up in case of retry.
    if (shutdown_tserver) {
      auto* ts = cluster_->tablet_server_by_uuid(shutdown_tserver->uuid());
      if (ts->IsShutdown()) {
        ASSERT_OK(ts->Restart());
      }
    }
    for (size_t idx = 0; idx < cluster_->num_tablet_servers(); ++idx) {
      auto* ts = cluster_->tablet_server(idx);
      ASSERT_OK(cluster_->SetFlag(ts, "log_inject_latency", "false"));
    }
    leader_tserver = nullptr;
    other_tserver = nullptr;
    shutdown_tserver = nullptr;

    ASSERT_OK(GetLeaderReplicaWithRetries(tablet_id_, &leader_tserver));
    ASSERT_OK(WriteSimpleTestRow(leader_tserver, tablet_id_,
                                 0 /* key */, 0 /* int_val */, "" /* string_val */, kTimeout));
    auto op_id = ASSERT_RESULT(GetLastOpIdForReplica(
        tablet_id_, leader_tserver, consensus::COMMITTED_OPID, kTimeout));
    ASSERT_OK(WaitForServersToAgree(kTimeout, tablet_servers_, tablet_id_, op_id.index));
    // Shutdown one tablet server that doesn't host the leader replica of the
    // target tablet and inject WAL latency to others.
    for (const auto& server : tservers) {
      auto* ts = cluster_->tablet_server_by_uuid(server->uuid());
      const bool is_leader = server->uuid() == leader_tserver->uuid();
      if (!is_leader && !shutdown_tserver) {
        shutdown_tserver = server;
        continue;
      }
      if (!is_leader && !other_tserver) {
        other_tserver = server;
      }
      // For this scenario it's important to reserve some inactivity intervals
      // for the follower between processing Raft messages from the leader.
      // If a vote request arrives while replica is busy with processing
      // Raft message from leader, it is rejected with 'busy' status before
      // evaluating the vote withholding interval.
      const auto mult = is_leader ? 2 : 1;
      const auto latency_ms = mult * kHeartbeatIntervalMs * kMaxMissedHeartbeatPeriods;
      ASSERT_OK(cluster_->SetFlag(ts, "log_inject_latency_ms_mean",
                                  std::to_string(latency_ms)));
      ASSERT_OK(cluster_->SetFlag(ts, "log_inject_latency_ms_stddev", "0"));
      ASSERT_OK(cluster_->SetFlag(ts, "log_inject_latency", "true"));
    }

    // Shutdown the third tablet server.
    cluster_->tablet_server_by_uuid(shutdown_tserver->uuid())->Shutdown();

    // Sanity check: make sure the leadership hasn't changed since the leader
    // has been determined.
    TServerDetails* current_leader;
    ASSERT_OK(GetLeaderReplicaWithRetries(tablet_id_, &current_leader));
    ASSERT_EQ(cluster_->tablet_server_index_by_uuid(leader_tserver->uuid()),
              cluster_->tablet_server_index_by_uuid(current_leader->uuid()));
  });

  // Get the Raft term from the established leader.
  consensus::ConsensusStatePB cstate;
  ASSERT_OK(GetConsensusState(leader_tserver, tablet_id_,
                              consensus::CONSENSUS_CONFIG_COMMITTED, kTimeout, &cstate));

  TestYcqlWorkload workload(cluster_.get());
  workload.set_table_name(kTableName);
  workload.set_timeout_allowed(true);
  workload.set_num_write_threads(1);
  workload.set_write_batch_size(1);
  // Make a 'space' for the artificial vote requests (see below) to arrive
  // while there is no activity on RaftConsensus::Update().
  workload.set_write_interval_millis(kHeartbeatIntervalMs);
  workload.Setup();
  workload.Start();

  // Issue rogue vote requests, imitating a disruptive tablet replica.
  const auto& shutdown_server_uuid = shutdown_tserver->uuid();
  const auto next_term = cstate.current_term() + 1;
  const auto targets = { leader_tserver, other_tserver };
  for (auto i = 0; i < 100; ++i) {
    SleepFor(MonoDelta::FromMilliseconds(kHeartbeatIntervalMs / 4));
    for (const auto* ts : targets) {
      auto s = RequestVote(ts, tablet_id_, shutdown_server_uuid,
                           next_term, MakeOpId(next_term + i, 0),
                           /*ignore_live_leader=*/ false,
                           /*is_pre_election=*/ false,
                           kTimeout);
      // Neither leader nor follower replica should grant 'yes' vote
      // since the healthy leader is there and doing well, sending Raft
      // transactions to be replicated.
      ASSERT_TRUE(s.IsInvalidArgument() || s.IsServiceUnavailable())
          << s.ToString();
      std::regex pattern(
          "("
              "because replica believes a valid leader to be alive"
          "|"
              "because replica is already servicing an update "
              "from a current leader or another vote"
          ")");
      ASSERT_TRUE(std::regex_search(s.ToString(), pattern));
    }
  }
}

// Checking that not yet committed split operation is correctly aborted after leader change and
// then new split op id is successfully set on all replicas after retry.
TEST_F(RaftConsensusITest, SplitOpId) {
  RpcController rpc;
  const auto kTimeout = 60s * kTimeMultiplier;

  ANNOTATE_UNPROTECTED_WRITE(FLAGS_num_tablet_servers) = 3;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_num_replicas) = 3;
  vector<string> ts_flags = {
    "--enable_leader_failure_detection=false"s,
  };
  vector<string> master_flags = {
    "--catalog_manager_wait_for_new_tablets_to_elect_leader=false"s,
    "--use_create_table_leader_hint=false"s,
  };
  ASSERT_NO_FATALS(BuildAndStart(ts_flags, master_flags));

  vector<TServerDetails*> tservers = TServerDetailsVector(tablet_servers_);
  ASSERT_EQ(FLAGS_num_tablet_servers, tservers.size());

  // Elect server 0 as leader and wait for log index 1 to propagate to all servers.
  TServerDetails* initial_leader = tservers[0];
  ASSERT_OK(StartElection(initial_leader, tablet_id_, kTimeout));
  ASSERT_OK(WaitForServersToAgree(kTimeout, tablet_servers_, tablet_id_, 1));
  ASSERT_OK(WaitUntilCommittedOpIdIndexIs(1, initial_leader, tablet_id_, kTimeout));

  LOG(INFO) << "Initial leader: " << initial_leader->uuid();

  auto pause_update_consensus = [&](ExternalTabletServer* tserver, bool value) {
    return cluster_->SetFlag(
        tserver, "TEST_follower_pause_update_consensus_requests", AsString(value));
  };

  for (auto* tserver : cluster_->tserver_daemons()) {
    if (tserver->uuid() != initial_leader->uuid()) {
      ASSERT_OK(pause_update_consensus(tserver, true));
    }
  }

  // Add SPLIT_OP to the leader.
  tablet::SplitTabletRequestPB req;
  req.set_tablet_id(tablet_id_);
  req.set_deprecated_new_tablet1_id(GenerateObjectId());
  req.set_deprecated_new_tablet2_id(GenerateObjectId());
  req.add_new_tablet_ids(req.deprecated_new_tablet1_id());
  req.add_new_tablet_ids(req.deprecated_new_tablet2_id());
  {
    const auto min_hash_code = std::numeric_limits<docdb::DocKeyHash>::max();
    const auto max_hash_code = std::numeric_limits<docdb::DocKeyHash>::min();
    const auto split_hash_code = (max_hash_code - min_hash_code) / 2 + min_hash_code;
    const auto partition_key = dockv::PartitionSchema::EncodeMultiColumnHashValue(split_hash_code);
    dockv::KeyBytes encoded_doc_key;
    dockv::DocKeyEncoderAfterTableIdStep(&encoded_doc_key).Hash(
        split_hash_code, dockv::KeyEntryValues());
    req.set_deprecated_split_encoded_key(encoded_doc_key.ToStringBuffer());
    req.set_deprecated_split_partition_key(partition_key);
    req.add_split_encoded_keys(req.deprecated_split_encoded_key());
    req.add_split_partition_keys(req.deprecated_split_partition_key());
  }
  req.set_dest_uuid(initial_leader->uuid());
  tserver::SplitTabletResponsePB resp;

  LOG(INFO) << "Sending Split RPC to the initial tablet leader";
  CountDownLatch split_latch(1);
  initial_leader->tserver_admin_proxy->SplitTabletAsync(req, &resp, &rpc, [&split_latch, &resp]() {
    LOG(INFO) << "Split RPC response: " << AsString(resp);
    split_latch.CountDown();
  });

  std::vector<OpIdPB> split_op_id_pbs;
  std::vector<OpId> split_op_ids;
  auto get_split_op_ids = [&]() -> Status {
    split_op_ids = VERIFY_RESULT(GetLastOpIdForEachReplica(
        tablet_id_, tservers, consensus::OpIdType::RECEIVED_OPID, kTimeout,
        consensus::OperationType::SPLIT_OP));
    return Status::OK();
  };

  ASSERT_OK(LoggedWaitFor([&]() -> Result<bool> {
    RETURN_NOT_OK(get_split_op_ids());
    return split_op_ids[0].term > 0;
  }, kTimeout, "Waiting for the initial leader to add SPLIT_OP to Raft log"));
  LOG(INFO) << "split_op_ids: " << AsString(split_op_ids);
  ASSERT_EQ(split_op_ids[1], OpId());
  ASSERT_EQ(split_op_ids[2], OpId());
  const auto split_op_id_first_try = split_op_ids[0];

  LOG(INFO) << "Stepping down initial tablet leader";
  ASSERT_OK(LeaderStepDown(initial_leader, tablet_id_, nullptr, kTimeout));

  TServerDetails* new_leader;
  ASSERT_OK(FindTabletLeader(tablet_servers_, tablet_id_, kTimeout, &new_leader));
  LOG(INFO) << "New leader: " << new_leader->uuid();

  ASSERT_OK(LoggedWaitFor(
      [&]() -> Result<bool> {
        RETURN_NOT_OK(get_split_op_ids());
        for (const auto& split_op_id : split_op_ids) {
          if (split_op_id != OpId()) {
            return false;
          }
        }
        return true;
      },
      kTimeout, "Waiting for SPLIT_OP to be aborted and split_op_id to be reset on all replicas"));
  split_latch.Wait();

  LOG(INFO) << "Pause update consensus on the old leader";
  for (auto* tserver : cluster_->tserver_daemons()) {
    if (tserver->uuid() == initial_leader->uuid()) {
      ASSERT_OK(pause_update_consensus(tserver, true));
    }
  }

  LOG(INFO) << "Sending Split RPC to the new tablet leader";
  rpc.Reset();
  split_latch.Reset(1);
  req.set_dest_uuid(new_leader->uuid());
  new_leader->tserver_admin_proxy->SplitTabletAsync(req, &resp, &rpc, [&split_latch, &resp]() {
    LOG(INFO) << "Split RPC response: " << AsString(resp);
    split_latch.CountDown();
  });

  ASSERT_OK(LoggedWaitFor([&]() -> Result<bool> {
    RETURN_NOT_OK(get_split_op_ids());
    for (size_t i = 0; i < tservers.size(); ++i) {
      if (tservers[i]->uuid() == new_leader->uuid() && split_op_ids[i].index > 0) {
        return true;
      }
    }
    return false;
  }, kTimeout, "Waiting for the new leader to add SPLIT_OP to Raft log"));
  LOG(INFO) << "split_op_ids: " << AsString(split_op_ids);

  // Make sure followers have split_op_id not yet set.
  for (size_t i = 0; i < tservers.size(); ++i) {
    if (tservers[i]->uuid() != new_leader->uuid()) {
      ASSERT_EQ(split_op_ids[i], OpId());
    }
  }

  LOG(INFO) << "Resume update consensus on all replicas";
  for (auto* tserver : cluster_->tserver_daemons()) {
    ASSERT_OK(pause_update_consensus(tserver, false));
  }

  ASSERT_OK(LoggedWaitFor([&]() -> Result<bool> {
    RETURN_NOT_OK(get_split_op_ids());
    for (auto& split_op_id : split_op_ids) {
      if (split_op_id == OpId()) {
        return false;
      }
    }
    return true;
  }, kTimeout, "Waiting for all replicas to add SPLIT_OP to Raft log"));
  LOG(INFO) << "split_op_ids: " << AsString(split_op_ids);

  for (auto& split_op_id : split_op_ids) {
    ASSERT_EQ(split_op_id, split_op_ids[0]);
  }
  ASSERT_GT(split_op_ids[0].term, split_op_id_first_try.term);
  ASSERT_GT(split_op_ids[0].index, split_op_id_first_try.index);

  split_latch.Wait();
}

TEST_F(RaftConsensusITest, CatchupAfterLeaderRestarted) {
  constexpr auto kEntriesPerLogIndexChunk = 1000;
  // We need enough ops to have more than one log index chunk.
  constexpr auto kNumOps = kEntriesPerLogIndexChunk + 100;
  constexpr auto kLogEntryOnDiskSizeBytesLowerBound = 10;

  std::vector<string> extra_flags;
  // Reduce number of entries per log index chunk to have more than one log index chunk quickly.
  extra_flags.push_back(Format("--TEST_entries_per_log_index_chuck=$0", kEntriesPerLogIndexChunk));
  // Reduce log segment size to have more than one log segment.
  extra_flags.push_back(
      Format("--log_segment_size_bytes=$0", kNumOps * kLogEntryOnDiskSizeBytesLowerBound));
  // Reduce retryable_request_timeout_secs to avoid replaying already flushed entries:
  extra_flags.push_back("--retryable_request_timeout_secs=0");
  ASSERT_NO_FATALS(BuildAndStart(extra_flags));

  const auto paused_ts_idx = 0;
  auto* paused_ts = cluster_->tablet_server(paused_ts_idx);

  // Pause a ts.
  ASSERT_OK(paused_ts->Pause());
  LOG(INFO)<< "Paused one of the replicas, starting to write...";

  ASSERT_NO_FATALS(WriteOpsToLeader(kNumOps, 1));

  LOG(INFO)<< "Written data. Flush tablet and restart the rest of the replicas";
  for (size_t ts_idx = 0; ts_idx < cluster_->num_tablet_servers(); ++ts_idx) {
    if (ts_idx != paused_ts_idx) {
      ASSERT_OK(cluster_->FlushTabletsOnSingleTServer(ts_idx, {tablet_id_}));
      cluster_->tablet_server(ts_idx)->Shutdown();
      ASSERT_OK(cluster_->tablet_server(ts_idx)->Restart());
    }
  }

  // Now unpause the replica, the lagging replica should eventually catch back up.
  ASSERT_OK(paused_ts->Resume());

  ASSERT_OK(WaitForServersToAgree(60s, tablet_servers_, tablet_id_, kNumOps));
}

// Test old leader ts-1 has operations not majority replicated and crashed.
// ts-2 becomes the new leader, but before NO_OP replicated on ts-3, it serves a read,
// and advanced the safe time lower bound.
// ts-1 becomes the leader again and replicated its pending operations with
// lower hybrid time to ts-1. ts-2 should be able to accept those operations.
TEST_F(RaftConsensusITest, GetSafeTimeBeforeNoOpReplicated) {
  const auto kTimeout = 30s * kTimeMultiplier;
  ASSERT_NO_FATALS(BuildAndStart());
  ASSERT_OK(WaitForServersToAgree(MonoDelta::FromSeconds(10), tablet_servers_,
                                  tablet_id_, 1));

  const auto leader_idx = CHECK_RESULT(cluster_->GetTabletLeaderIndex(tablet_id_));
  const auto follower_idx = (leader_idx + 1) % 3;
  const auto other_follower_idx = (leader_idx + 2) % 3;

  const auto leader = cluster_->tablet_server(leader_idx);

  // Pause one follower and write one more row.
  const auto follower = cluster_->tablet_server(follower_idx);
  follower->Shutdown();
  ASSERT_OK(cluster_->WaitForTSToCrash(follower));
  // Write two rows: (0, 0, "0") (1, 1, "0").
  ASSERT_NO_FATALS(WriteOpsToLeader(/* num_writes = */ 2, /* size_bytes = */ 1));
  std::vector<string> results;
  ASSERT_NO_FATALS(WaitForRowCount(
      tablet_servers_[leader->uuid()]->tserver_proxy.get(), 2, &results));

  // Reject update consensus requests on other_follower. It must already know that both rows are
  // committed: as the next leader it skips the NO_OP and so cannot commit them itself, and the
  // commit-index-only update for the second row may still be deferred.
  const auto other_follower = cluster_->tablet_server(other_follower_idx);
  ASSERT_OK(WaitUntilCommittedOpIdIndexIs(
      3, tablet_servers_[other_follower->uuid()].get(), tablet_id_, kTimeout));
  ASSERT_OK(
      cluster_->SetFlag(other_follower, "TEST_follower_reject_update_consensus_requests", "true"));

  // Update (0, 0, "0") => (0, 0, "00") on leader, but not commited.
  ASSERT_NO_FATALS(
      WriteOpsToLeader(/* num_writes = */ 1, /* size_bytes = */ 2, /* accept_failure = */ true));

  SleepFor(2s * kTimeMultiplier);

  other_follower->Shutdown();
  ASSERT_OK(cluster_->WaitForTSToCrash(other_follower));

  // Shutdown leader and then start the other two followers.
  leader->Shutdown();
  ASSERT_OK(cluster_->WaitForTSToCrash(leader));
  ASSERT_OK(follower->Restart(ExternalMiniClusterOptions::kDefaultStartCqlProxy,
                              {std::make_pair("enable_leader_failure_detection", "false")}));
  ASSERT_OK(cluster_->WaitForTabletsRunning(follower, kTimeout));

  // Discard the last op to avoid NoOp replicated to follower.
  ASSERT_OK(other_follower->Restart(
      ExternalMiniClusterOptions::kDefaultStartCqlProxy,
      {std::make_pair("TEST_leader_skip_no_op", "true")}));

  // Wait rows: (0, 0, "0") (1, 1, "0") replicated on follower.
  ASSERT_OK(WaitUntilCommittedOpIdIndexIs(
      3, tablet_servers_[follower->uuid()].get(), tablet_id_, kTimeout));

  ASSERT_OK(other_follower->Pause());
  ASSERT_OK(leader->Restart());
  ASSERT_OK(cluster_->WaitForTabletsRunning(leader, kTimeout));

  ASSERT_OK(WaitUntilLeader(tablet_servers_[leader->uuid()].get(), tablet_id_, kTimeout));

  ASSERT_OK(other_follower->Resume());

  ASSERT_OK(WaitForServersToAgree(MonoDelta::FromSeconds(10), tablet_servers_,
                                  tablet_id_, 5));
}

// Test new leader starts accepting writes before old leader finishes all reads.
// See more in https://github.com/yugabyte/yugabyte-db/issues/18121
TEST_F(RaftConsensusITest, OldLeaderLeaseTooOldOnNewLeader) {
  ASSERT_NO_FATALS(BuildAndStart());
  ASSERT_OK(WaitForServersToAgree(MonoDelta::FromSeconds(10), tablet_servers_,
                                  tablet_id_, 1));
  ASSERT_OK(cluster_->SetFlagOnTServers("TEST_skip_election_when_fail_detected", "true"));
  ASSERT_OK(cluster_->SetFlagOnTServers("ht_lease_duration_ms", "5000"));
  ASSERT_OK(cluster_->SetFlagOnTServers("leader_lease_duration_ms", "5000"));

  const auto leader_idx = CHECK_RESULT(cluster_->GetTabletLeaderIndex(tablet_id_));
  const auto follower_idx = (leader_idx + 1) % 3;
  const auto other_follower_idx = (leader_idx + 2) % 3;

  ASSERT_NO_FATALS(
      WriteOpsToLeader(/* num_writes = */ 1, /* size_bytes = */ 1, /* accept_failure = */ false));
  ASSERT_OK(WaitForServersToAgree(MonoDelta::FromSeconds(10), tablet_servers_,
                                  tablet_id_, 2));

  // Pause one follower, and wait until the old leader lease on it is expired. It must already know
  // index 2 is committed: the commit-index-only update may still be deferred.
  const auto follower = cluster_->tablet_server(follower_idx);
  ASSERT_OK(WaitUntilCommittedOpIdIndexIs(
      2, tablet_servers_[follower->uuid()].get(), tablet_id_, MonoDelta::FromSeconds(10)));
  ASSERT_OK(
      cluster_->SetFlag(follower, "TEST_follower_reject_update_consensus_requests", "true"));
  ASSERT_OK(follower->Pause());
  SleepFor(5s);

  const auto old_leader = cluster_->tablet_server(leader_idx);
  // To reject NoOp of the new term.
  ASSERT_OK(
      cluster_->SetFlag(old_leader, "TEST_follower_reject_update_consensus_requests", "true"));
  std::vector<string> results;
  ASSERT_NO_FATALS(WaitForRowCount(
      tablet_servers_[old_leader->uuid()]->tserver_proxy.get(), 1, &results));

  // Pause the other follower and step down the current leader.
  const auto other_follower = cluster_->tablet_server(other_follower_idx);
  ASSERT_OK(cluster_->SetFlag(
      other_follower, "TEST_request_vote_respond_leader_still_alive", "true"));

  ASSERT_OK(cluster_->SetFlag(old_leader, "TEST_pause_before_getting_safe_time", "true"));
  TestThreadHolder thread_holder;
  thread_holder.AddThreadFunctor([&] {
    vector<string> results;
    ASSERT_NO_FATALS(ScanReplica(tablet_servers_[old_leader->uuid()]->tserver_proxy.get(),
                                 &results,
                                 YBConsistencyLevel::STRONG));
  });
  SleepFor(1s);

  ASSERT_OK(follower->Resume());
  ASSERT_OK(LeaderStepDown(
      tablet_servers_[old_leader->uuid()].get(),
      tablet_id_, tablet_servers_[follower->uuid()].get(),
      10s));
  ASSERT_OK(WaitUntilLeader(
    tablet_servers_[follower->uuid()].get(), tablet_id_, 10s,
    consensus::LeaderLeaseCheckMode::DONT_NEED_LEASE));

  // Pause the old leader and let the new leader replicate NoOp to the other follower.
  ASSERT_OK(old_leader->Pause());

  // Wait for the NoOp of new term has been replicated on the other follower.
  ASSERT_OK(WaitUntilCommittedOpIdIndexIs(
      3, tablet_servers_[other_follower->uuid()].get(), tablet_id_, 10s));
  ASSERT_NO_FATALS(
      WriteOpsToLeader(/* num_writes = */ 1, /* size_bytes = */ 2, /* accept_failure = */ false));
  ASSERT_OK(WaitUntilCommittedOpIdIndexIs(
      4, tablet_servers_[other_follower->uuid()].get(), tablet_id_, 10s));

  // Resume the old leader and resume DoGetSafeTime on it. It will get a safe time with kNow
  // and update max_safe_time_returned_with_lease_.
  ASSERT_OK(old_leader->Resume());
  ASSERT_OK(cluster_->SetFlag(old_leader, "TEST_pause_before_getting_safe_time", "false"));
  thread_holder.WaitAndStop(10s);
  ASSERT_OK(
      cluster_->SetFlag(old_leader, "TEST_follower_reject_update_consensus_requests", "false"));
  ASSERT_OK(WaitUntilCommittedOpIdIndexIs(
      4, tablet_servers_[old_leader->uuid()].get(), tablet_id_, 10s));
}

// Test ConsensusMetadata::Flush failed when updaing current term.
TEST_F(RaftConsensusITest, LeaderChangeWithConsensusMetadaFlushFailed) {
  ASSERT_NO_FATALS(BuildAndStart());
  ASSERT_OK(WaitForServersToAgree(MonoDelta::FromSeconds(10), tablet_servers_,
                                  tablet_id_, 1));

  const auto leader_idx = CHECK_RESULT(cluster_->GetTabletLeaderIndex(tablet_id_));
  const auto follower_idx = (leader_idx + 1) % 3;
  const auto new_leader_idx = (leader_idx + 2) % 3;

  const auto follower = cluster_->tablet_server(follower_idx);
  ASSERT_OK(cluster_->SetFlag(follower, "TEST_error_before_flushing_consensus_metadata", "true"));
  ASSERT_OK(cluster_->SetFlag(follower, "TEST_request_vote_respond_leader_still_alive", "true"));
  ASSERT_OK(follower->Pause());

  const auto old_leader = cluster_->tablet_server(leader_idx);
  const auto new_leader = cluster_->tablet_server(new_leader_idx);
  ASSERT_OK(LeaderStepDown(
      tablet_servers_[old_leader->uuid()].get(),
      tablet_id_, tablet_servers_[new_leader->uuid()].get(),
      10s));
  ASSERT_OK(WaitUntilLeader(
    tablet_servers_[new_leader->uuid()].get(), tablet_id_, 10s,
    consensus::LeaderLeaseCheckMode::NEED_LEASE));

  ASSERT_OK(follower->Resume());

  ASSERT_OK(WaitForServersToAgree(MonoDelta::FromSeconds(10), tablet_servers_,
                                  tablet_id_, 2));
}

TEST_F(RaftConsensusITest, UpdateConsensusFollowerFailedAfterStartReplicaOperation) {
  MonoDelta kTimeout = MonoDelta::FromSeconds(30);
  ASSERT_NO_FATALS(BuildAndStart());
  ASSERT_OK(WaitForServersToAgree(kTimeout, tablet_servers_,
                                  tablet_id_, 1));

  const auto leader_idx = CHECK_RESULT(cluster_->GetTabletLeaderIndex(tablet_id_));
  const auto follower_idx = (leader_idx + 1) % FLAGS_num_replicas;
  const auto follower = cluster_->tablet_server(follower_idx);

  TServerDetails* leader_tserver = nullptr;
  ASSERT_OK(GetLeaderReplicaWithRetries(tablet_id_, &leader_tserver));

  // assume the write sends the request with {ht, propagated_safe_time} = {2, 1} to all followers.
  // 'follower_idx' should have propagated_safe_time_=1 after the write.
  ASSERT_OK(WriteSimpleTestRow(leader_tserver, tablet_id_,
                               0 /* key */, 0 /* int_val */, "" /* string_val */, kTimeout));
  SleepFor(2s);

  // enable the flag so the new write request will be rejected but update propagated_safe_time of
  // the follower.
  ASSERT_OK(cluster_->SetFlag(follower, "TEST_follower_fail_retryable_register", "true"));

  // assume the write sends the request with {ht, propagated_safe_time} = {4, 3} to the followers.
  // At 'follower_idx': the request will be rejected and the propagated_safe_time_ should not be
  // changed.
  ASSERT_OK(WriteSimpleTestRow(leader_tserver, tablet_id_,
                               1 /* key */, 0 /* int_val */, "" /* string_val */, kTimeout));
  SleepFor(2s);

  // assume the write sends the request with {ht, propagated_safe_time} = {6, 5} to the followers.
  // For 'follower_idx', the leader will send both writes (ht=4 and 6) with propagated_safe_time=5.
  // In 'follower_idx', the propagated_safe_time_ is still 1 which is less than 4 and 6, so it will
  // not trigger the fatal "New operation's hybrid time too low".
  ASSERT_OK(WriteSimpleTestRow(leader_tserver, tablet_id_,
                                2 /* key */, 0 /* int_val */, "" /* string_val */, kTimeout));
  SleepFor(2s);

  // assert the follower should not crash.
  ASSERT_TRUE(follower->IsProcessAlive()) << "Tablet server " << follower_idx << " crashed";
}

// A follower can acknowledge ops that are still only in its own process memory, because the
// durability wait in UpdateReplica() is armed on "did this request carry new messages" instead of
// "is the watermark I am about to report already written". Killing it ungracefully before its
// appender catches up leaves the entry on no follower, and an election won by the replicas that
// never had it makes the loss permanent.
//
// Real leader, real heartbeats and retransmissions, real client write, SIGKILL, real election;
// nothing is injected into consensus by hand.
//
// Freeze the victim's appender, write a few rows so it parks inside Log::Sync(), make the other
// follower reject UpdateConsensus so the victim is the only possible second acknowledgement, write
// one more row, SIGKILL the victim and then the leader, restart the victim and let the survivors
// elect so the new term overwrites that index.
//
// The park writes come first on purpose. ProcessBatch() does the writev per batch and only reaches
// Sync() on the nullptr sentinel, so the pause point is after the writev: a victim row written
// while the appender was still idle would reach the page cache and survive the kill.
//
// The caller asserts a mechanism-agnostic invariant: every write that returned success to the
// client must be readable afterwards.
void RaftConsensusITest::RunPhantomAckScenario(PhantomAckScenarioResult* result) {
  const auto kTimeout = 30s * kTimeMultiplier;
  const auto kWriteTimeout = 10s * kTimeMultiplier;
  const std::string kBaselineMarker = "phantom_ack_baseline";
  const std::string kParkMarker = "phantom_ack_park";
  const std::string kVictimMarker = "phantom_ack_victim";

  ASSERT_NO_FATALS(BuildAndStart());
  ASSERT_OK(WaitForServersToAgree(kTimeout, tablet_servers_, tablet_id_, 1));

  const auto leader_idx = ASSERT_RESULT(cluster_->GetTabletLeaderIndex(tablet_id_));
  const auto victim_idx = (leader_idx + 1) % FLAGS_num_replicas;
  const auto other_idx = (leader_idx + 2) % FLAGS_num_replicas;

  ExternalTabletServer* const leader_ets = cluster_->tablet_server(leader_idx);
  ExternalTabletServer* const victim_ets = cluster_->tablet_server(victim_idx);
  ExternalTabletServer* const other_ets = cluster_->tablet_server(other_idx);

  TServerDetails* const leader = tablet_servers_[leader_ets->uuid()].get();
  TServerDetails* const victim = tablet_servers_[victim_ets->uuid()].get();
  TServerDetails* const other = tablet_servers_[other_ets->uuid()].get();
  ASSERT_TRUE(leader != nullptr && victim != nullptr && other != nullptr);
  LOG(INFO) << "Phantom-ack scenario: leader=" << leader->uuid()
            << " victim=" << victim->uuid() << " other=" << other->uuid();

  // The victim keeps processing heartbeats throughout (with the fix on, some fail while its
  // appender is parked), and each processed request snoozes its own failure detector on arrival.
  // Suppressing failure-detector elections keeps the term stable anyway, since the rejecting
  // follower returns before it would snooze its own detector. The election in step 5 is
  // requested explicitly instead.
  ASSERT_OK(cluster_->SetFlagOnTServers("TEST_skip_election_when_fail_detected", "true"));

  // 1. Baseline row.
  ASSERT_OK(WriteSimpleTestRow(leader, tablet_id_, 0, 0, kBaselineMarker, kWriteTimeout));
  result->acked_markers.push_back(kBaselineMarker);
  ASSERT_OK(WaitForServersToAgree(kTimeout, tablet_servers_, tablet_id_, 2));

  // 2. Freeze the victim's appender. Log::Sync() spins at its very first statement, so the writes
  // that follow drive the appender thread into that spin and it stops draining its queue.
  //
  // The pause flag is process-wide while Log::Sync() is per tablet, and the log line it emits
  // carries no tablet id, so seeing the line proves some appender on the victim has parked but not
  // that this tablet's has. A few writes make it very likely, and a mis-sequenced run cannot pass
  // silently: if this tablet's appender had not parked yet, the victim's WAL would not be
  // stalled, the write below would be acknowledged through an honest majority, and the
  // ASSERT_NOK in the test would fail.
  {
    LogWaiter log_waiter(victim_ets, "Pausing due to flag TEST_pause_before_wal_sync");
    ASSERT_OK(cluster_->SetFlag(victim_ets, "TEST_pause_before_wal_sync", "true"));
    for (int32_t key = 1; key <= 3; ++key) {
      ASSERT_OK(WriteSimpleTestRow(leader, tablet_id_, key, key, kParkMarker, kWriteTimeout));
    }
    result->acked_markers.push_back(kParkMarker);
    ASSERT_OK(log_waiter.WaitFor(kTimeout));
  }
  // Settle: the writes above return once the leader has a majority, which it gets from itself and
  // the other follower, so the victim may still be a moment behind them.
  SleepFor(2s * kTimeMultiplier);
  LOG(INFO) << "Victim " << victim->uuid() << " appender is parked in Log::Sync()";

  // 3. Take the other follower out of the majority.
  ASSERT_OK(
      cluster_->SetFlag(other_ets, "TEST_follower_reject_update_consensus_requests", "true"));

  // 4. The write that only a phantom acknowledgement can commit.
  result->victim_write_status =
      WriteSimpleTestRow(leader, tablet_id_, 4, 4, kVictimMarker, kWriteTimeout);
  LOG(INFO) << "Victim-row write returned: " << result->victim_write_status;
  if (result->victim_write_status.ok()) {
    result->acked_markers.push_back(kVictimMarker);
  }

  // 5. Kill the victim while its appender is still parked, then the leader. The victim loses
  // everything that was still queued; the leader is the only replica that ever had the victim row.
  victim_ets->Shutdown();
  leader_ets->Shutdown();
  ASSERT_FALSE(victim_ets->IsProcessAlive());
  ASSERT_FALSE(leader_ets->IsProcessAlive());

  ASSERT_OK(
      cluster_->SetFlag(other_ets, "TEST_follower_reject_update_consensus_requests", "false"));
  ASSERT_OK(victim_ets->Restart());
  ASSERT_OK(cluster_->SetFlag(victim_ets, "TEST_skip_election_when_fail_detected", "true"));
  ASSERT_OK(cluster_->WaitForTabletsRunning(victim_ets, kTimeout));

  // The two survivors are a majority of the original three, so they can elect between themselves.
  // Neither has the victim row, so the new leader's NO_OP overwrites that index.
  TabletServerMapUnowned survivors;
  survivors[victim->uuid()] = victim;
  survivors[other->uuid()] = other;
  ASSERT_OK(StartElection(other, tablet_id_, kTimeout));
  ASSERT_OK(WaitUntilLeader(other, tablet_id_, kTimeout));
  ASSERT_OK(WaitForServersToAgree(kTimeout, survivors, tablet_id_, 2));

  // 6. Read both survivors. The rows are collected from every survivor, so a marker counts as
  // having survived if any of them still holds it.
  for (auto* replica : {other, victim}) {
    std::vector<std::string> rows;
    ASSERT_NO_FATALS(ScanReplica(replica->tserver_proxy.get(), &rows));
    LOG(INFO) << "Rows on survivor " << replica->uuid() << ": " << AsString(rows);
    result->rows_after_recovery.insert(result->rows_after_recovery.end(), rows.begin(), rows.end());
  }

  // The dead leader is deliberately left down. Its own copy of the victim row was applied and is
  // never rolled back, so it would show the divergence from the other side; this test is about what
  // the surviving quorum, and therefore the client, can still read.
}

// Nothing that was acknowledged to the client may be lost.
TEST_F(RaftConsensusITest, PhantomAckFixPreventsCommittedDataLoss) {
  PhantomAckScenarioResult result;
  ASSERT_NO_FATALS(RunPhantomAckScenario(&result));

  // Guard against a vacuous pass: with the fix on, the victim never acknowledges beyond its
  // written watermark (its empty-dedup responses fail at the wait bound), so no majority is
  // reachable and the write must not be acknowledged. If this succeeds, the scenario did not
  // exercise the phantom-ack path.
  ASSERT_NOK(result.victim_write_status)
      << "Write was acknowledged with only the leader and a follower that had not written the op; "
      << "the fix did not take effect, so the rest of this test would prove nothing";

  for (const auto& marker : result.acked_markers) {
    ASSERT_TRUE(result.Survived(marker))
        << "Row '" << marker << "' was acknowledged to the client but is gone after the failure "
        << "sequence. Rows found: " << AsString(result.rows_after_recovery);
  }
}

}  // namespace tserver
}  // namespace yb
