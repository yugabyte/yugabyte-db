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

#pragma once

#include <memory>
#include <type_traits>

#include "yb/consensus/consensus.fwd.h"

#include "yb/gutil/ref_counted.h"

#include "yb/util/enums.h"
#include "yb/util/math_util.h"
#include "yb/util/strongly_typed_bool.h"

namespace yb {
namespace consensus {

class Consensus;
class ConsensusContext;
class ConsensusRoundCallback;
class ConsensusMetadata;
class LWReplicateMsgsHolder;
class DormantRaftManager;
class MultiRaftManager;
class PeerProxyFactory;
class PeerMessageQueue;
class RaftConsensus;
class ReplicateMsg;
class ReplicateMsgsHolder;
class RetryableRequests;
class SafeOpIdWaiter;

struct ConsensusOptions;
struct ConsensusBootstrapInfo;
struct LeaderState;
struct ReadOpsResult;
struct XClusterReadOpsResult;
struct RetryableRequestsCounts;
struct StateChangeContext;

class ConsensusRound;
typedef scoped_refptr<ConsensusRound> ConsensusRoundPtr;
typedef std::vector<ConsensusRoundPtr> ConsensusRounds;

class ConsensusServiceProxy;
typedef std::unique_ptr<ConsensusServiceProxy> ConsensusServiceProxyPtr;

class LeaderElection;
typedef scoped_refptr<LeaderElection> LeaderElectionPtr;

class Peer;
using PeerPtr = std::shared_ptr<Peer>;

class PeerProxy;
typedef std::unique_ptr<PeerProxy> PeerProxyPtr;

class PostponedApply;
using PostponedApplyPtr = std::unique_ptr<PostponedApply>;

class MultiRaftHeartbeatBatcher;
struct DormantGrant;
struct DormantHeartbeat;
struct DormantLeaderTablet;
class DormantFollowerTablet;
using DormantFollowerTabletPtr = std::shared_ptr<DormantFollowerTablet>;
using MultiRaftHeartbeatBatcherPtr = std::shared_ptr<MultiRaftHeartbeatBatcher>;

using ConsensusPtr = std::shared_ptr<Consensus>;
using RaftConsensusPtr = std::shared_ptr<RaftConsensus>;

struct LeaderElectionData;

// The elected Leader (this peer) can be in not-ready state because it's not yet synced.
// The state reflects the real leader status: not-leader, leader-not-ready, leader-ready.
// Not-ready status means that the leader is not ready to serve up-to-date read requests.
YB_DEFINE_ENUM(LeaderStatus,
    (NOT_LEADER)
    (LEADER_BUT_NO_OP_NOT_COMMITTED)
    (LEADER_BUT_OLD_LEADER_MAY_HAVE_LEASE)
    (LEADER_BUT_NO_MAJORITY_REPLICATED_LEASE)
    (LEADER_AND_READY));

typedef int64_t ConsensusTerm;

using ReplicateMsgPtr = std::shared_ptr<LWReplicateMsg>;
using ReplicateMsgs = std::vector<ReplicateMsgPtr>;

YB_STRONGLY_TYPED_BOOL(TEST_SuppressVoteRequest);
YB_STRONGLY_TYPED_BOOL(PreElection);
YB_STRONGLY_TYPED_BOOL(FlushConsensusMeta);
YB_STRONGLY_TYPED_BOOL(HaveMoreMessages);

// Temporary typedef for lightweight protobuf migration
using RaftPeerMsg = RaftPeerPB;

} // namespace consensus

} // namespace yb
