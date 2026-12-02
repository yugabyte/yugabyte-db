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
#include <condition_variable>
#include <deque>
#include <map>
#include <numeric>
#include <thread>

#include <gtest/gtest.h>

#include "yb/common/opid.h"
#include "yb/common/schema.h"
#include "yb/common/wire_protocol-test-util.h"

#include "yb/consensus/consensus-test-util.h"
#include "yb/consensus/log.h"
#include "yb/consensus/log_util.h"
#include "yb/consensus/opid_util.h"

#include "yb/fs/fs_manager.h"

#include "yb/rpc/messenger.h"

#include "yb/server/hybrid_clock.h"

#include "yb/util/metrics.h"
#include "yb/util/scope_exit.h"
#include "yb/util/status_log.h"
#include "yb/util/test_macros.h"
#include "yb/util/test_util.h"
#include "yb/util/threadpool.h"
#include "yb/util/to_stream.h"
#include "yb/util/tsan_util.h"

using namespace std::chrono_literals;

METRIC_DECLARE_entity(tablet);
DECLARE_int32(stuck_peer_call_threshold_ms);
DECLARE_bool(force_recover_from_stuck_peer_call);
DECLARE_int32(consensus_max_outstanding_requests_per_peer);
DECLARE_int32(raft_heartbeat_interval_ms);

namespace yb::consensus {

using log::Log;
using log::LogOptions;
using rpc::Messenger;
using rpc::MessengerBuilder;
using std::shared_ptr;
using std::unique_ptr;
using std::string;

const char* kTableId = "test-peers-table";
const char* kTabletId = "test-peers-tablet";
const char* kLeaderUuid = "peer-0";
const char* kFollowerUuid = "peer-1";

class ConsensusPeersTest : public YBTest {
 public:
  ConsensusPeersTest()
      : metric_entity_(METRIC_ENTITY_tablet.Instantiate(&metric_registry_, "peer-test")),
        schema_(GetSimpleTestSchema()) {
  }

  void SetUp() override {
    YBTest::SetUp();
    MessengerBuilder bld("test");
    messenger_ = ASSERT_RESULT(bld.Build());
    ASSERT_OK(ThreadPoolBuilder("test-raft-pool").Build(&raft_pool_));
    raft_pool_token_ = raft_pool_->NewToken(ThreadPool::ExecutionMode::CONCURRENT);
    ASSERT_OK(ThreadPoolBuilder("log").Build(&log_thread_pool_));
    fs_manager_.reset(new FsManager(env_.get(), GetTestPath("fs_root"), "tserver_test"));

    ASSERT_OK(fs_manager_->CreateInitialFileSystemLayout());
    ASSERT_OK(fs_manager_->CheckAndOpenFileSystemRoots());
    ASSERT_OK(Log::Open(options_,
                       kTabletId,
                       fs_manager_->GetFirstTabletWalDirOrDie(kTableId, kTabletId),
                       fs_manager_->uuid(),
                       schema_,
                       /*schema_version=*/0,
                       /*table_metric_entity=*/nullptr,
                       /*tablet_metric_entity=*/nullptr,
                       /*read_wal_mem_tracker=*/nullptr,
                       log_thread_pool_.get(),
                       log_thread_pool_.get(),
                       log_thread_pool_.get(),
                       &log_));
    clock_.reset(new server::HybridClock());
    ASSERT_OK(clock_->Init());

    consensus_.reset(new TestRaftConsensusQueueIface());
    raft_notifications_pool_ = std::make_unique<rpc::ThreadPool>(rpc::ThreadPoolOptions {
      .name = "raft_notifications",
      .max_workers = rpc::ThreadPoolOptions::kUnlimitedWorkers
    });
    message_queue_.reset(new PeerMessageQueue(
        metric_entity_,
        log_.get(),
        /*server_tracker=*/nullptr,
        /*parent_tracker=*/nullptr,
        FakeRaftPeerPB(kLeaderUuid),
        kTabletId,
        clock_,
        /*context=*/nullptr,
        std::make_unique<rpc::Strand>(raft_notifications_pool_.get())));
    message_queue_->RegisterObserver(consensus_.get());

    message_queue_->Init(OpId::Min());
    message_queue_->SetLeaderMode(OpId::Min(),
                                  OpId().term,
                                  OpId::Min(),
                                  OpId(),
                                  BuildRaftConfigPBForTests(3));
  }

  void TearDown() override {
    ASSERT_OK(log_->WaitUntilAllFlushed());
    log_thread_pool_->Shutdown();
    raft_pool_->Shutdown();
    messenger_->Shutdown();
  }

  DelayablePeerProxy<NoOpTestPeerProxy>* NewRemotePeer(
      const string& peer_name,
      std::shared_ptr<Peer>* peer) {
    RaftPeerPB peer_pb;
    peer_pb.set_permanent_uuid(peer_name);
    auto proxy_ptr = new DelayablePeerProxy<NoOpTestPeerProxy>(
        raft_pool_.get(), new NoOpTestPeerProxy(raft_pool_.get(), peer_pb));
    *peer = CHECK_RESULT(Peer::NewRemotePeer(
        peer_pb, kTabletId, kLeaderUuid, PeerProxyPtr(proxy_ptr), message_queue_.get(),
        nullptr /* multi raft batcher */, raft_pool_token_.get(),
        nullptr /* consensus */, messenger_.get()));
    return proxy_ptr;
  }

  void CheckLastLogEntry(int64_t term, int64_t index) {
    ASSERT_EQ(log_->GetLatestEntryOpId(), OpId(term, index));
  }

  void CheckLastRemoteEntry(
      DelayablePeerProxy<NoOpTestPeerProxy>* proxy, int64_t term, int64_t index) {
    ASSERT_EQ(proxy->proxy()->last_received(), OpId(term, index));
  }

 protected:
  unique_ptr<ThreadPool> raft_pool_;
  std::unique_ptr<TestRaftConsensusQueueIface> consensus_;
  MetricRegistry metric_registry_;
  scoped_refptr<MetricEntity> metric_entity_;
  std::unique_ptr<FsManager> fs_manager_;
  unique_ptr<ThreadPool> log_thread_pool_;
  scoped_refptr<Log> log_;
  std::unique_ptr<PeerMessageQueue> message_queue_;
  const Schema schema_;
  LogOptions options_;
  unique_ptr<ThreadPoolToken> raft_pool_token_;
  scoped_refptr<server::Clock> clock_;
  std::unique_ptr<Messenger> messenger_;
  std::unique_ptr<rpc::ThreadPool> raft_notifications_pool_;
};

// Tests that a remote peer is correctly built and tracked
// by the message queue.
// After the operations are considered done the proxy (which
// simulates the other endpoint) should reflect the replicated
// messages.
TEST_F(ConsensusPeersTest, TestRemotePeer) {
  // We use a majority size of 2 since we make one fake remote peer
  // in addition to our real local log.

  std::shared_ptr<Peer> remote_peer;
  auto se = ScopeExit([&remote_peer] {
    // This guarantees that the Peer object doesn't get destroyed if there is a pending request.
    remote_peer->Close();
  });

  DelayablePeerProxy<NoOpTestPeerProxy>* proxy = NewRemotePeer(kFollowerUuid, &remote_peer);

  // Append a bunch of messages to the queue.
  AppendReplicateMessagesToQueue(message_queue_.get(), clock_, 1, 20);

  // signal the peer there are requests pending.
  ASSERT_OK(remote_peer->SignalRequest(RequestTriggerMode::kNonEmptyOnly));

  // Now wait on the status of the last operation. This will complete once the peer has logged all
  // requests.
  consensus_->WaitForMajorityReplicatedIndex(20);
  // Verify that the replicated watermark corresponds to the last replicated message.
  CheckLastRemoteEntry(proxy, 2, 20);
}

TEST_F(ConsensusPeersTest, TestLocalAppendAndRemotePeerDelay) {
  // Create a set of remote peers.
  std::shared_ptr<Peer> remote_peer1;
  NewRemotePeer("peer-1", &remote_peer1);

  std::shared_ptr<Peer> remote_peer2;
  DelayablePeerProxy<NoOpTestPeerProxy>* remote_peer2_proxy =
      NewRemotePeer("peer-2", &remote_peer2);

  auto se = ScopeExit([&remote_peer1, &remote_peer2] {
    // This guarantees that the Peer objects don't get destroyed if there is a pending request.
    remote_peer1->Close();
    remote_peer2->Close();
  });

  // Delay the response from the second remote peer.
  const auto kAppendDelayTime = 1s;
  log_->TEST_SetSleepDuration(kAppendDelayTime);
  remote_peer2_proxy->DelayResponse();
  auto se2 = ScopeExit([this, &remote_peer2_proxy] {
    log_->TEST_SetSleepDuration(0s);
    remote_peer2_proxy->Respond(TestPeerProxy::Method::kUpdate);
  });

  // Append one message to the queue.
  const auto start_time = MonoTime::Now();
  OpIdPB first = MakeOpId(0, 1);
  AppendReplicateMessagesToQueue(message_queue_.get(), clock_, first.index(), 1);

  ASSERT_OK(remote_peer1->SignalRequest(RequestTriggerMode::kNonEmptyOnly));
  ASSERT_OK(remote_peer2->SignalRequest(RequestTriggerMode::kNonEmptyOnly));

  // Replication should time out, because of the delayed response.
  consensus_->WaitForMajorityReplicatedIndex(first.index());
  const auto elapsed_time = MonoTime::Now() - start_time;
  LOG(INFO) << "Replication elapsed time: " << elapsed_time;
  // Replication should take at least as much time as it takes the local peer to append, because
  // there is only one remote peer that is responding.
  ASSERT_GE(elapsed_time, kAppendDelayTime);
}

TEST_F(ConsensusPeersTest, TestRemotePeers) {
  // Create a set of remote peers.
  std::shared_ptr<Peer> remote_peer1;
  DelayablePeerProxy<NoOpTestPeerProxy>* remote_peer1_proxy =
      NewRemotePeer("peer-1", &remote_peer1);

  std::shared_ptr<Peer> remote_peer2;
  DelayablePeerProxy<NoOpTestPeerProxy>* remote_peer2_proxy =
      NewRemotePeer("peer-2", &remote_peer2);

  auto se = ScopeExit([&remote_peer1, &remote_peer2] {
    // This guarantees that the Peer objects don't get destroyed if there is a pending request.
    remote_peer1->Close();
    remote_peer2->Close();
  });

  // Delay the response from the second remote peer.
  remote_peer2_proxy->DelayResponse();

  // Append one message to the queue.
  OpId first(0, 1);

  AppendReplicateMessagesToQueue(message_queue_.get(), clock_, first.index, 1);

  ASSERT_OK(remote_peer1->SignalRequest(RequestTriggerMode::kNonEmptyOnly));
  ASSERT_OK(remote_peer2->SignalRequest(RequestTriggerMode::kNonEmptyOnly));

  // Now wait for the message to be replicated, this should succeed since
  // majority = 2 and only one peer was delayed. The majority is made up
  // of remote-peer1 and the local log.
  consensus_->WaitForMajorityReplicatedIndex(first.index);

  SCOPED_TRACE(Format(
      "Written to log locally: $0, Received by peer1: {$1}, by peer2: {$2}",
      log_->GetLatestEntryOpId(),
      remote_peer1_proxy->proxy()->last_received(),
      remote_peer2_proxy->proxy()->last_received()));

  CheckLastLogEntry(first.term, first.index);
  CheckLastRemoteEntry(remote_peer1_proxy, first.term, first.index);

  remote_peer2_proxy->Respond(TestPeerProxy::Method::kUpdate);
  // Wait until all peers have replicated the message, otherwise
  // when we add the next one remote_peer2 might find the next message
  // in the queue and will replicate it, which is not what we want.
  while (message_queue_->TEST_GetAllReplicatedIndex() != first) {
    std::this_thread::sleep_for(1ms);
  }

  // Now append another message to the queue.
  AppendReplicateMessagesToQueue(message_queue_.get(), clock_, 2, 1);

  // We should not see it replicated, even after 10ms,
  // since only the local peer replicates the message.
  SleepFor(MonoDelta::FromMilliseconds(10));
  ASSERT_FALSE(consensus_->IsMajorityReplicated(2));

  // Signal one of the two remote peers.
  ASSERT_OK(remote_peer1->SignalRequest(RequestTriggerMode::kNonEmptyOnly));
  // We should now be able to wait for it to replicate, since two peers (a majority)
  // have replicated the message.
  consensus_->WaitForMajorityReplicatedIndex(2);
}

// Regression test for KUDU-699: even if a peer isn't making progress,
// and thus always has data pending, we should be able to close the peer.
TEST_F(ConsensusPeersTest, TestCloseWhenRemotePeerDoesntMakeProgress) {
  auto mock_proxy = new MockedPeerProxy(raft_pool_.get());
  auto peer = ASSERT_RESULT(Peer::NewRemotePeer(
      FakeRaftPeerPB(kFollowerUuid), kTabletId, kLeaderUuid, PeerProxyPtr(mock_proxy),
      message_queue_.get(), nullptr /* multi raft batcher */,
      raft_pool_token_.get(), nullptr /* consensus */,
      messenger_.get()));

  // Make the peer respond without making any progress -- it always returns
  // that it has only replicated op 0.0. When we see the response, we always
  // decide that more data is pending, and we want to send another request.
  ConsensusResponsePB peer_resp;
  peer_resp.set_responder_uuid(kFollowerUuid);
  peer_resp.set_responder_term(0);
  peer_resp.mutable_status()->mutable_last_received()->CopyFrom(
      MakeOpId(0, 0));
  peer_resp.mutable_status()->mutable_last_received_current_leader()->CopyFrom(
      MakeOpId(0, 0));
  peer_resp.mutable_status()->set_last_committed_idx(0);

  mock_proxy->set_update_response(peer_resp);

  // Add an op to the queue and start sending requests to the peer.
  AppendReplicateMessagesToQueue(message_queue_.get(), clock_, 1, 1);
  ASSERT_OK(peer->SignalRequest(RequestTriggerMode::kAlwaysSend));

  // We should be able to close the peer even though it has more data pending.
  peer->Close();
}

TEST_F(ConsensusPeersTest, TestDontSendOneRpcPerWriteWhenPeerIsDown) {
  auto mock_proxy = new MockedPeerProxy(raft_pool_.get());
  auto peer = ASSERT_RESULT(Peer::NewRemotePeer(
      FakeRaftPeerPB(kFollowerUuid), kTabletId, kLeaderUuid, PeerProxyPtr(mock_proxy),
      message_queue_.get(), nullptr /* multi raft batcher */, raft_pool_token_.get(),
      nullptr /* consensus */,
      messenger_.get()));

  auto se = ScopeExit([&peer] {
    // This guarantees that the Peer object doesn't get destroyed if there is a pending request.
    peer->Close();
  });

  // Initial response has to be successful -- otherwise we'll consider the peer "new" and only send
  // heartbeat RPCs.
  ConsensusResponsePB initial_resp;
  initial_resp.set_responder_uuid(kFollowerUuid);
  initial_resp.set_responder_term(0);
  initial_resp.mutable_status()->mutable_last_received()->CopyFrom(
      MakeOpId(1, 1));
  initial_resp.mutable_status()->mutable_last_received_current_leader()->CopyFrom(
      MakeOpId(1, 1));
  initial_resp.mutable_status()->set_last_committed_idx(0);
  mock_proxy->set_update_response(initial_resp);

  AppendReplicateMessagesToQueue(message_queue_.get(), clock_, 1, 1);
  LOG(INFO) << "Initial SignalRequest";
  ASSERT_OK(peer->SignalRequest(RequestTriggerMode::kAlwaysSend));
  LOG(INFO) << "Initial SignalRequest done";

  // Now wait for the message to be replicated, this should succeed since the local (leader) peer
  // always acks and the follower also acked this time.
  consensus_->WaitForMajorityReplicatedIndex(1);
  LOG(INFO) << "Message replicated, setting error response";

  // Set up the peer to respond with an error.
  ConsensusResponsePB error_resp;
  error_resp.mutable_error()->set_code(tserver::TabletServerErrorPB::UNKNOWN_ERROR);
  StatusToPB(STATUS(NotFound, "fake error"), error_resp.mutable_error()->mutable_status());
  mock_proxy->set_update_response(error_resp);

  // Up to this point we might have sent a lot of updates: we get the response from the fake peer
  // that it accepted our entry, we consider it replicated, and we are trying to tell the fake peer
  // about that, but it replies with the same canned response without bumping up the committed
  // index. We can keep spinning in this loop for a few hundred times until we replace the response
  // with an error. At the end of the test we should just consider the UpdateAsync calls made after
  // this point.
  int initial_update_count = mock_proxy->update_count();

  // Add a bunch of messages to the queue.
  for (int i = 2; i <= 100; i++) {
    AppendReplicateMessagesToQueue(message_queue_.get(), clock_, i, /* count */ 1);
    ASSERT_OK(peer->SignalRequest(RequestTriggerMode::kNonEmptyOnly));
    // Sleep for a longer time during the first iteration so we have a higher chance of handling
    // the response and incrementing failed_attempts_.
    std::this_thread::sleep_for(i == 2 ? 100ms : 2ms);
  }

  LOG(INFO) << YB_EXPR_TO_STREAM(mock_proxy->update_count());
  LOG(INFO) << YB_EXPR_TO_STREAM(initial_update_count);
  // Check that we didn't attempt to send one UpdateConsensus call per
  // Write. 100 writes might have taken a second or two, though, so it's
  // OK to have called UpdateConsensus() a few times due to regularly
  // scheduled heartbeats.
  ASSERT_LT(mock_proxy->update_count() - initial_update_count, 5);
}

// Holds UpdateConsensus calls until the test answers them, playing a follower whose log ends at
// last_received(). Process() applies a call to that log as RaftConsensus::Update would; Reply()
// delivers the response. Doing them separately lets a test reorder replies without reordering
// processing.
class ScriptedPeerProxy : public PeerProxy {
 public:
  struct Call {
    OpId preceding;
    // The last op the call carries, or its preceding op if it carries none.
    OpId last;
    bool pipelined = false;
    bool has_lease = false;
    LWConsensusResponsePB* response = nullptr;
    rpc::ResponseCallback callback;
  };

  ScriptedPeerProxy(ThreadPool* pool, std::string uuid) : pool_(pool), uuid_(std::move(uuid)) {}

  void UpdateAsync(const LWConsensusRequestPB* request,
                   RequestTriggerMode trigger_mode,
                   LWConsensusResponsePB* response,
                   rpc::RpcController* controller,
                   const rpc::ResponseCallback& callback) override {
    Call call;
    call.preceding = OpId::FromPB(request->preceding_id());
    call.last = request->ops().empty() ? call.preceding : OpId::FromPB(request->ops().back().id());
    call.pipelined = request->pipelined();
    call.has_lease = request->has_ht_lease_expiration();
    call.response = response;
    call.callback = callback;
    caller_term_ = request->caller_term();
    std::lock_guard lock(mutex_);
    calls_.push_back(std::move(call));
  }

  void RequestConsensusVoteAsync(const VoteRequestPB* request,
                                 VoteResponsePB* response,
                                 rpc::RpcController* controller,
                                 const rpc::ResponseCallback& callback) override {
    LOG(FATAL) << "Not expected";
  }

  size_t num_calls() {
    std::lock_guard lock(mutex_);
    return calls_.size();
  }

  Status WaitForCalls(size_t count) {
    return WaitFor(
        [this, count] { return num_calls() >= count; }, 10s, Format("$0 calls", count));
  }

  Call call(size_t idx) {
    std::lock_guard lock(mutex_);
    CHECK_LT(idx, calls_.size());
    return calls_[idx];
  }

  OpId last_received() {
    std::lock_guard lock(mutex_);
    return last_received_;
  }

  void Process(size_t idx) {
    std::lock_guard lock(mutex_);
    auto& call = calls_[idx];
    auto* response = call.response;
    response->Clear();
    if (last_received_.index < call.preceding.index) {
      auto* error = response->mutable_status()->mutable_error();
      error->set_code(ConsensusErrorPB::PRECEDING_ENTRY_DIDNT_MATCH);
      StatusToPB(STATUS(IllegalState, "LMP mismatch"), error->mutable_status());
    } else if (call.last.index > last_received_.index) {
      last_received_ = call.last;
    }
    response->ref_responder_uuid(uuid_);
    response->set_responder_term(caller_term_);
    last_received_.ToPB(response->mutable_status()->mutable_last_received());
    last_received_.ToPB(response->mutable_status()->mutable_last_received_current_leader());
    response->mutable_status()->set_last_committed_idx(last_received_.index);
  }

  void ProcessWithError(size_t idx) {
    std::lock_guard lock(mutex_);
    auto* response = calls_[idx].response;
    response->Clear();
    response->mutable_error()->set_code(tserver::TabletServerErrorPB::UNKNOWN_ERROR);
    StatusToPB(STATUS(NotFound, "fake error"), response->mutable_error()->mutable_status());
  }

  void Reply(size_t idx) {
    rpc::ResponseCallback callback;
    {
      std::lock_guard lock(mutex_);
      callback = calls_[idx].callback;
    }
    CHECK_OK(pool_->SubmitFunc(callback));
  }

  void Respond(size_t idx) {
    Process(idx);
    Reply(idx);
  }

 private:
  ThreadPool* const pool_;
  const std::string uuid_;
  std::atomic<int64_t> caller_term_{0};
  std::mutex mutex_;
  std::vector<Call> calls_ GUARDED_BY(mutex_);
  OpId last_received_ GUARDED_BY(mutex_) = OpId(0, 0);
};

class ConsensusPeersPipelineTest : public ConsensusPeersTest {
 protected:
  void SetUp() override {
    ConsensusPeersTest::SetUp();
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_consensus_max_outstanding_requests_per_peer) = 3;
    // Heartbeats would add calls the tests do not expect.
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_raft_heartbeat_interval_ms) = 1000000;
    proxy_ = new ScriptedPeerProxy(raft_pool_.get(), kFollowerUuid);
    peer_ = ASSERT_RESULT(Peer::NewRemotePeer(
        FakeRaftPeerPB(kFollowerUuid), kTabletId, kLeaderUuid, PeerProxyPtr(proxy_),
        message_queue_.get(), nullptr /* multi raft batcher */, raft_pool_token_.get(),
        nullptr /* consensus */, messenger_.get()));
  }

  void TearDown() override {
    peer_->Close();
    ConsensusPeersTest::TearDown();
  }

  void Append(int64_t first, int64_t count) {
    AppendReplicateMessagesToQueue(message_queue_.get(), clock_, first, count);
    next_index_ = first + count;
  }

  // Appends `count` ops and signals the peer, as RaftConsensus does after a write.
  void Write(int64_t count) {
    Append(next_index_, count);
    ASSERT_OK(peer_->SignalRequest(RequestTriggerMode::kNonEmptyOnly));
  }

  // Connects to the peer and replicates ops 1..5, so that its last exchange succeeded and nothing
  // is in flight. Returns the number of calls made.
  size_t Connect() {
    Append(1, 5);
    CHECK_OK(peer_->SignalRequest(RequestTriggerMode::kAlwaysSend));
    // A status-only request that the empty follower rejects, then ops 1..5.
    CHECK_OK(proxy_->WaitForCalls(1));
    proxy_->Respond(0);
    CHECK_OK(proxy_->WaitForCalls(2));
    CHECK(!proxy_->call(1).pipelined);
    CHECK_EQ(proxy_->call(1).last.index, 5);
    proxy_->Respond(1);
    consensus_->WaitForMajorityReplicatedIndex(5);
    return 2;
  }

  // Waits a little, then checks that no call beyond the first `count` was made.
  void AssertNumCalls(size_t count) {
    SleepFor(100ms * kTimeMultiplier);
    ASSERT_EQ(proxy_->num_calls(), count);
  }

  // Waits a little, then checks that calls beyond the first `count` only carry the commit index.
  void AssertNoOpsSentAfter(size_t count) {
    SleepFor(100ms * kTimeMultiplier);
    for (auto i = count; i < proxy_->num_calls(); ++i) {
      auto call = proxy_->call(i);
      ASSERT_EQ(call.last, call.preceding) << i;
      ASSERT_FALSE(call.pipelined) << i;
    }
  }

  PeerMessageQueue::TrackedPeer TrackedFollower() {
    return message_queue_->GetTrackedPeerForTests(kFollowerUuid);
  }

  ScriptedPeerProxy* proxy_ = nullptr;
  std::shared_ptr<Peer> peer_;
  int64_t next_index_ = 1;
};

// Ops written while a request is in flight go out right away, each request continuing where the
// previous one ended, until the configured number of requests are in flight.
TEST_F(ConsensusPeersPipelineTest, SendsNewOpsWhileRequestsAreInFlight) {
  size_t n = Connect();

  ASSERT_NO_FATALS(Write(2));  // 6..7
  ASSERT_OK(proxy_->WaitForCalls(n + 1));
  ASSERT_NO_FATALS(Write(2));  // 8..9
  ASSERT_OK(proxy_->WaitForCalls(n + 2));
  ASSERT_NO_FATALS(Write(1));  // 10
  ASSERT_OK(proxy_->WaitForCalls(n + 3));
  // Three requests in flight: no room for 11.
  ASSERT_NO_FATALS(Write(1));
  ASSERT_NO_FATALS(AssertNumCalls(n + 3));

  auto head = proxy_->call(n);
  ASSERT_FALSE(head.pipelined);
  ASSERT_EQ(head.preceding.index, 5);
  ASSERT_EQ(head.last.index, 7);
  for (size_t i = n + 1; i != n + 3; ++i) {
    auto call = proxy_->call(i);
    ASSERT_TRUE(call.pipelined) << i;
    ASSERT_TRUE(call.has_lease) << i;
    ASSERT_EQ(call.preceding, proxy_->call(i - 1).last) << i;
  }
  ASSERT_EQ(proxy_->call(n + 2).last.index, 10);

  // The first reply makes room, and 11 goes out behind the two requests still in flight.
  proxy_->Respond(n);
  ASSERT_OK(proxy_->WaitForCalls(n + 4));
  auto call = proxy_->call(n + 3);
  ASSERT_TRUE(call.pipelined);
  ASSERT_EQ(call.preceding.index, 10);
  ASSERT_EQ(call.last.index, 11);
  for (size_t i = n + 1; i != n + 4; ++i) {
    proxy_->Respond(i);
  }
  consensus_->WaitForMajorityReplicatedIndex(11);
  ASSERT_NO_FATALS(AssertNoOpsSentAfter(n + 4));
}

// With the flag at 1 nothing is pipelined: a write waits for the request in flight.
TEST_F(ConsensusPeersPipelineTest, OneOutstandingRequest) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_consensus_max_outstanding_requests_per_peer) = 1;
  size_t n = Connect();
  ASSERT_NO_FATALS(Write(2));
  ASSERT_OK(proxy_->WaitForCalls(n + 1));
  ASSERT_NO_FATALS(Write(2));
  ASSERT_NO_FATALS(AssertNumCalls(n + 1));
  proxy_->Respond(n);
  ASSERT_OK(proxy_->WaitForCalls(n + 2));
  auto call = proxy_->call(n + 1);
  ASSERT_FALSE(call.pipelined);
  ASSERT_EQ(call.preceding.index, 7);
  ASSERT_EQ(call.last.index, 9);
  proxy_->Respond(n + 1);
  consensus_->WaitForMajorityReplicatedIndex(9);
}

// A reply that arrives after the reply to a later request carries nothing new and is dropped, and
// each reply confirms only the lease its own request granted.
TEST_F(ConsensusPeersPipelineTest, RepliesOutOfOrderAndLeases) {
  size_t n = Connect();
  ASSERT_NO_FATALS(Write(2));  // 6..7
  ASSERT_OK(proxy_->WaitForCalls(n + 1));
  // Lets the second request grant a later lease than the first.
  SleepFor(20ms);
  ASSERT_NO_FATALS(Write(2));  // 8..9
  ASSERT_OK(proxy_->WaitForCalls(n + 2));

  proxy_->Process(n);
  proxy_->Process(n + 1);
  proxy_->Reply(n);
  consensus_->WaitForMajorityReplicatedIndex(7);
  auto tracked = TrackedFollower();
  ASSERT_EQ(tracked.last_received.index, 7);
  ASSERT_LT(tracked.leader_lease_expiration.last_received,
            tracked.leader_lease_expiration.last_sent);
  ASSERT_LT(tracked.leader_ht_lease_expiration.last_received,
            tracked.leader_ht_lease_expiration.last_sent);

  proxy_->Reply(n + 1);
  consensus_->WaitForMajorityReplicatedIndex(9);
  auto tracked_after = TrackedFollower();
  ASSERT_EQ(tracked_after.leader_lease_expiration.last_received,
            tracked_after.leader_lease_expiration.last_sent);
  ASSERT_EQ(tracked_after.leader_ht_lease_expiration.last_received,
            tracked_after.leader_ht_lease_expiration.last_sent);

  // Now the reverse: the later reply first, then the earlier one, which must not move the peer
  // back.
  ASSERT_NO_FATALS(Write(1));  // 10
  ASSERT_OK(proxy_->WaitForCalls(n + 3));
  ASSERT_NO_FATALS(Write(1));  // 11
  ASSERT_OK(proxy_->WaitForCalls(n + 4));
  proxy_->Process(n + 2);
  proxy_->Process(n + 3);
  proxy_->Reply(n + 3);
  consensus_->WaitForMajorityReplicatedIndex(11);
  proxy_->Reply(n + 2);
  ASSERT_OK(WaitFor([this] { return TrackedFollower().last_received.index == 11; }, 10s, "11"));
  SleepFor(100ms);
  ASSERT_EQ(TrackedFollower().last_received.index, 11);
  ASSERT_EQ(TrackedFollower().next_index, 12);
  ASSERT_NO_FATALS(AssertNoOpsSentAfter(n + 4));
}

// A pipelined request that the follower rejects for lacking its preceding op restarts the pipeline
// from what the follower has. The reply to the earlier request, still in flight, is then ignored.
TEST_F(ConsensusPeersPipelineTest, LogMatchingMismatchRestartsPipeline) {
  size_t n = Connect();
  ASSERT_NO_FATALS(Write(2));  // 6..7
  ASSERT_OK(proxy_->WaitForCalls(n + 1));
  ASSERT_NO_FATALS(Write(2));  // 8..9
  ASSERT_OK(proxy_->WaitForCalls(n + 2));
  ASSERT_TRUE(proxy_->call(n + 1).pipelined);

  // The pipelined request overtakes the first one at the follower.
  proxy_->Respond(n + 1);
  ASSERT_OK(proxy_->WaitForCalls(n + 3));
  auto retry = proxy_->call(n + 2);
  ASSERT_FALSE(retry.pipelined);
  ASSERT_EQ(retry.preceding.index, 5);
  ASSERT_EQ(retry.last.index, 9);

  // Ops written now wait: the follower's last reply was a rejection.
  ASSERT_NO_FATALS(Write(1));  // 10
  ASSERT_NO_FATALS(AssertNumCalls(n + 3));

  // The first request arrives late; its reply belongs to the abandoned pipeline.
  proxy_->Respond(n);
  ASSERT_NO_FATALS(AssertNumCalls(n + 3));
  ASSERT_EQ(TrackedFollower().last_received.index, 5);

  proxy_->Respond(n + 2);
  ASSERT_OK(proxy_->WaitForCalls(n + 4));
  auto call = proxy_->call(n + 3);
  ASSERT_FALSE(call.pipelined);
  ASSERT_EQ(call.preceding.index, 9);
  ASSERT_EQ(call.last.index, 10);
  proxy_->Respond(n + 3);
  consensus_->WaitForMajorityReplicatedIndex(10);
}

// An error stops pipelining until a request goes through again; until then writes wait for the
// heartbeat, as they do with one request in flight.
TEST_F(ConsensusPeersPipelineTest, ErrorStopsPipelining) {
  size_t n = Connect();
  ASSERT_NO_FATALS(Write(2));  // 6..7
  ASSERT_OK(proxy_->WaitForCalls(n + 1));
  ASSERT_NO_FATALS(Write(2));  // 8..9
  ASSERT_OK(proxy_->WaitForCalls(n + 2));

  proxy_->ProcessWithError(n);
  proxy_->Reply(n);
  ASSERT_OK(WaitFor([this] { return peer_->failed_attempts() == 1; }, 10s, "failed attempt"));
  ASSERT_NO_FATALS(Write(1));  // 10
  ASSERT_NO_FATALS(AssertNumCalls(n + 2));
  // The pipelined request did reach the follower, but its pipeline is gone.
  proxy_->Respond(n + 1);
  ASSERT_NO_FATALS(AssertNumCalls(n + 2));

  // The heartbeat retries, with the backoff that follows an error.
  ASSERT_OK(peer_->SignalRequest(RequestTriggerMode::kAlwaysSend));
  ASSERT_OK(proxy_->WaitForCalls(n + 3));
  ASSERT_FALSE(proxy_->call(n + 2).pipelined);
  // Not pipelined behind a retry either.
  ASSERT_NO_FATALS(Write(1));  // 11
  ASSERT_NO_FATALS(AssertNumCalls(n + 3));

  // Once a request goes through, the rest follows.
  for (size_t i = n + 2;; ++i) {
    ASSERT_OK(proxy_->WaitForCalls(i + 1));
    proxy_->Respond(i);
    if (proxy_->call(i).last.index == 11) {
      break;
    }
  }
  consensus_->WaitForMajorityReplicatedIndex(11);
  ASSERT_EQ(peer_->failed_attempts(), 0);
}

// Closing the peer with requests in flight drops their replies.
TEST_F(ConsensusPeersPipelineTest, CloseWithRequestsInFlight) {
  size_t n = Connect();
  for (int i = 0; i != 3; ++i) {
    ASSERT_NO_FATALS(Write(1));
    ASSERT_OK(proxy_->WaitForCalls(n + i + 1));
  }
  peer_->Close();
  for (size_t i = n; i != n + 3; ++i) {
    proxy_->Respond(i);
  }
  ASSERT_NO_FATALS(AssertNumCalls(n + 3));
}

// Answers every UpdateConsensus call after a fixed round trip, as an in-order follower, and records
// when each op was first sent and when its acknowledgement reached the leader.
class FixedRttPeerProxy : public PeerProxy {
 public:
  using TimePoint = std::chrono::steady_clock::time_point;

  FixedRttPeerProxy(ThreadPool* pool, std::string uuid, std::chrono::microseconds rtt)
      : pool_(pool), uuid_(std::move(uuid)), rtt_(rtt), thread_([this] { Run(); }) {}

  ~FixedRttPeerProxy() {
    {
      std::lock_guard lock(mutex_);
      stop_ = true;
    }
    cond_.notify_all();
    thread_.join();
  }

  void UpdateAsync(const LWConsensusRequestPB* request,
                   RequestTriggerMode trigger_mode,
                   LWConsensusResponsePB* response,
                   rpc::RpcController* controller,
                   const rpc::ResponseCallback& callback) override {
    std::lock_guard lock(mutex_);
    ++num_calls_;
    if (request->pipelined()) {
      ++num_pipelined_calls_;
    }
    auto now = std::chrono::steady_clock::now();
    for (const auto& op : request->ops()) {
      sent_.emplace(op.id().index(), now);
    }
    auto preceding = OpId::FromPB(request->preceding_id());
    response->Clear();
    if (last_received_.index < preceding.index) {
      auto* error = response->mutable_status()->mutable_error();
      error->set_code(ConsensusErrorPB::PRECEDING_ENTRY_DIDNT_MATCH);
      StatusToPB(STATUS(IllegalState, "LMP mismatch"), error->mutable_status());
    } else if (!request->ops().empty()) {
      last_received_ = std::max(last_received_, OpId::FromPB(request->ops().back().id()));
    }
    response->ref_responder_uuid(uuid_);
    response->set_responder_term(request->caller_term());
    last_received_.ToPB(response->mutable_status()->mutable_last_received());
    last_received_.ToPB(response->mutable_status()->mutable_last_received_current_leader());
    response->mutable_status()->set_last_committed_idx(last_received_.index);
    pending_.push_back(Pending{now + rtt_, last_received_.index, callback});
    cond_.notify_all();
  }

  void RequestConsensusVoteAsync(const VoteRequestPB* request,
                                 VoteResponsePB* response,
                                 rpc::RpcController* controller,
                                 const rpc::ResponseCallback& callback) override {
    LOG(FATAL) << "Not expected";
  }

  size_t num_calls() {
    std::lock_guard lock(mutex_);
    return num_calls_;
  }

  size_t num_pipelined_calls() {
    std::lock_guard lock(mutex_);
    return num_pipelined_calls_;
  }

  TimePoint WhenSent(int64_t index) {
    std::lock_guard lock(mutex_);
    auto it = sent_.find(index);
    CHECK(it != sent_.end()) << index;
    return it->second;
  }

  TimePoint WhenAcked(int64_t index) {
    std::lock_guard lock(mutex_);
    auto it = acked_.lower_bound(index);
    CHECK(it != acked_.end()) << index;
    return it->second;
  }

 private:
  struct Pending {
    TimePoint due;
    int64_t last_received;
    rpc::ResponseCallback callback;
  };

  void Run() {
    std::unique_lock lock(mutex_);
    while (!stop_) {
      if (pending_.empty()) {
        cond_.wait(lock);
        continue;
      }
      if (std::chrono::steady_clock::now() < pending_.front().due) {
        cond_.wait_until(lock, pending_.front().due);
        continue;
      }
      auto pending = std::move(pending_.front());
      pending_.pop_front();
      if (acked_.empty() || acked_.rbegin()->first < pending.last_received) {
        acked_.emplace(pending.last_received, std::chrono::steady_clock::now());
      }
      lock.unlock();
      CHECK_OK(pool_->SubmitFunc(pending.callback));
      lock.lock();
    }
  }

  ThreadPool* const pool_;
  const std::string uuid_;
  const std::chrono::microseconds rtt_;
  std::mutex mutex_;
  std::condition_variable cond_;
  bool stop_ = false;
  size_t num_calls_ = 0;
  size_t num_pipelined_calls_ = 0;
  std::map<int64_t, TimePoint> sent_;
  // Last index acknowledged by a reply -> when the reply was delivered.
  std::map<int64_t, TimePoint> acked_;
  OpId last_received_ = OpId(0, 0);
  std::deque<Pending> pending_;
  std::thread thread_;
};

// With one request in flight, an op written while the follower holds a request waits for that
// request's reply before it is even sent. Here the follower answers after a fixed 2 ms round trip
// and an op is written every 250 us. Logs, for each mode, how long ops waited to be sent and how
// long until the follower's acknowledgement reached the leader. Timing on a shared machine is too
// noisy to assert on.
TEST_F(ConsensusPeersTest, PipelineReplicationLatency) {
  constexpr auto kRtt = 2ms;
  constexpr auto kWriteInterval = 250us;
  constexpr int kOpsPerPhase = 400;
  auto proxy = new FixedRttPeerProxy(raft_pool_.get(), kFollowerUuid, kRtt);
  auto peer = ASSERT_RESULT(Peer::NewRemotePeer(
      FakeRaftPeerPB(kFollowerUuid), kTabletId, kLeaderUuid, PeerProxyPtr(proxy),
      message_queue_.get(), nullptr /* multi raft batcher */, raft_pool_token_.get(),
      nullptr /* consensus */, messenger_.get()));
  auto se = ScopeExit([&peer] { peer->Close(); });

  int64_t next_index = 1;
  auto run_phase = [&](int max_outstanding) {
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_consensus_max_outstanding_requests_per_peer) =
        max_outstanding;
    const auto calls_before = proxy->num_calls();
    const auto pipelined_before = proxy->num_pipelined_calls();
    std::vector<std::pair<int64_t, FixedRttPeerProxy::TimePoint>> written;
    for (int i = 0; i != kOpsPerPhase; ++i) {
      AppendReplicateMessagesToQueue(message_queue_.get(), clock_, next_index, 1);
      written.emplace_back(next_index, std::chrono::steady_clock::now());
      ++next_index;
      CHECK_OK(peer->SignalRequest(RequestTriggerMode::kNonEmptyOnly));
      std::this_thread::sleep_for(kWriteInterval);
    }
    consensus_->WaitForMajorityReplicatedIndex(next_index - 1);
    using Micros = std::chrono::duration<double, std::micro>;
    std::vector<double> acked;
    double send_wait = 0;
    for (const auto& [index, at] : written) {
      acked.push_back(Micros(proxy->WhenAcked(index) - at).count());
      send_wait += Micros(proxy->WhenSent(index) - at).count();
    }
    std::sort(acked.begin(), acked.end());
    const auto pipelined_calls = proxy->num_pipelined_calls() - pipelined_before;
    LOG(INFO) << "max outstanding " << max_outstanding << ": ops waited "
              << send_wait / written.size() << " us on average to be sent; acknowledged after "
              << std::accumulate(acked.begin(), acked.end(), 0.0) / acked.size()
              << " us on average, p50 " << acked[acked.size() / 2] << " us, p99 "
              << acked[acked.size() * 99 / 100] << " us; " << proxy->num_calls() - calls_before
              << " UpdateConsensus calls, " << pipelined_calls << " pipelined";
    return pipelined_calls;
  };

  // Connect first, so both phases start in steady state.
  AppendReplicateMessagesToQueue(message_queue_.get(), clock_, next_index++, 1);
  ASSERT_OK(peer->SignalRequest(RequestTriggerMode::kAlwaysSend));
  consensus_->WaitForMajorityReplicatedIndex(1);

  ASSERT_EQ(run_phase(1), 0);
  ASSERT_GT(run_phase(4), 0);
}
} // namespace yb::consensus
