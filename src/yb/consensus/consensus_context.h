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

#include "yb/common/common_fwd.h"

#include "yb/consensus/consensus_fwd.h"
#include "yb/consensus/consensus_types.pb.h"

#include "yb/util/status_fwd.h"

namespace yb {
namespace consensus {

// State that ConsensusContext::PostponeApply keeps for the operation it postponed.
class PostponedApply {
 public:
  virtual ~PostponedApply() = default;
};

class ConsensusContext {
 public:
  // Factory for replica transactions.
  // An implementation of this factory must be registered prior to consensus
  // start, and is used to create transactions when the consensus implementation receives
  // messages from the leader.
  //
  // Replica transactions execute the following way:
  //
  // - When a ReplicateMsg is first received from the leader, the Consensus
  //   instance creates the ConsensusRound and calls StartReplicaOperation().
  //   This will trigger the Prepare(). At the same time replica consensus
  //   instance immediately stores the ReplicateMsg in the Log. Once the replicate
  //   message is stored in stable storage an ACK is sent to the leader (i.e. the
  //   replica Consensus instance does not wait for Prepare() to finish).
  virtual Status StartReplicaOperation(
      const ConsensusRoundPtr& context, HybridTime propagated_safe_time) = 0;

  virtual void SetPropagatedSafeTime(HybridTime ht) = 0;

  // Set the propagated safe time of the mvcc.
  virtual void SetMvccPropagatedSafeTime(HybridTime ht) = 0;

  virtual bool ShouldApplyWrite() = 0;

  // Returns true if writes are hard-stopped on any backing store (regular_db or intents_db).
  // Unlike ShouldApplyWrite(), this only checks for hard stops (not delays) and is safe
  // to call outside ReplicaState's lock. Used by RaftConsensus::Update() to reject
  // UpdateConsensus RPCs before acquiring update_mutex_, preventing RPC thread pile-up
  // when a DB is stalled. See #30728.
  virtual bool AreWritesStopped() = 0;

  // Returns non-null if a follower should postpone applying the non-write operation, without
  // holding ReplicaState's lock, until a later update from the leader. The result is passed back to
  // the next call for the same operation. Leaders do not postpone.
  // Called under ReplicaState's lock, so it must not block.
  virtual PostponedApplyPtr PostponeApply(
      const LWReplicateMsg& replicate_msg, PostponedApplyPtr postponed) = 0;

  // Performs steps to prepare request for peer.
  // For instance it could enqueue some operations to the Raft.
  //
  // Returns the current safe time, so we can send it from leaders to followers.
  virtual Result<HybridTime> PreparePeerRequest() = 0;

  // This is called every time majority-replicated watermarks (OpId / leader leases) change. This is
  // used for updating the "propagated safe time" value in MvccManager and unblocking readers
  // waiting for it to advance, and notifying async write operations of completion.
  virtual Status MajorityReplicated(const OpId& committed_op_id) = 0;

  // This is called when a LEADER transitions to a follower or learner.
  virtual void BecomeReplica() = 0;

  // This is called every time the Raft config was changed and replicated.
  // This is used to notify the higher layer about the config change. Currently it's
  // needed to update the internal flag in the MvccManager to return a correct safe
  // time value for a read/write operation in case of RF==1 mode.
  virtual void ChangeConfigReplicated(const RaftConfigPB& config) = 0;

  // See DB::GetCurrentVersionNumSSTFiles
  virtual uint64_t NumSSTFiles() = 0;

  // Register listener that will be invoked when number of SST files changed.
  // Listener could be set only once and then reset.
  virtual void ListenNumSSTFilesChanged(std::function<void()> listener) = 0;

  // Whether post-split compaction is still pending on this tablet.
  virtual bool PendingPostSplitCompaction() = 0;

  // Checks whether operation with provided op id and type could be added to the log.
  virtual Status CheckOperationAllowed(
      const OpId& op_id, consensus::OperationType op_type) = 0;

  virtual ~ConsensusContext() = default;
};

} // namespace consensus
} // namespace yb
