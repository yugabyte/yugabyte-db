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

#include "yb/consensus/leader_election.h"

#include <functional>
#include <mutex>

#include "yb/common/wire_protocol.h"

#include "yb/consensus/consensus_peers.h"
#include "yb/consensus/metadata.pb.h"

#include "yb/gutil/map-util.h"
#include "yb/gutil/port.h"
#include "yb/gutil/strings/join.h"

#include "yb/rpc/rpc_controller.h"

#include "yb/util/format.h"
#include "yb/util/logging.h"
#include "yb/util/net/net_util.h"
#include "yb/util/status.h"
#include "yb/util/status_format.h"

using namespace std::literals;

namespace yb {
namespace consensus {

using std::string;
using strings::Substitute;

///////////////////////////////////////////////////
// VoteCounter
///////////////////////////////////////////////////

VoteCounter::VoteCounter(size_t num_voters, size_t majority_size)
  : num_voters_(num_voters),
    majority_size_(majority_size) {
  CHECK_LE(majority_size, num_voters);
  CHECK_GT(num_voters_, 0);
  CHECK_GT(majority_size_, 0);
}

Status VoteCounter::RegisterVote(const std::string& voter_uuid, ElectionVote vote,
                                 bool* is_duplicate) {
  // Handle repeated votes.
  if (PREDICT_FALSE(ContainsKey(votes_, voter_uuid))) {
    // Detect changed votes.
    ElectionVote prior_vote = votes_[voter_uuid];
    if (PREDICT_FALSE(prior_vote != vote)) {
      return STATUS_FORMAT(
          InvalidArgument,
          "Peer $0 voted a different way twice in the same election. "
          "First vote: $1, second vote: $2.",
          voter_uuid, prior_vote, vote);
    }

    // This was just a duplicate. Allow the caller to log it but don't change
    // the voting record.
    *is_duplicate = true;
    return Status::OK();
  }

  // Sanity check to ensure we did not exceed the allowed number of voters.
  if (PREDICT_FALSE(yes_votes_ + no_votes_ == num_voters_)) {
    // More unique voters than allowed!
    return STATUS(InvalidArgument, Substitute(
        "Vote from peer $0 would cause the number of votes to exceed the expected number of "
        "voters, which is $1. Votes already received from the following peers: {$2}",
        voter_uuid,
        num_voters_,
        JoinKeysIterator(votes_.begin(), votes_.end(), ", ")));
  }

  // This is a valid vote, so store it.
  InsertOrDie(&votes_, voter_uuid, vote);
  switch (vote) {
    case ElectionVote::kGranted:
      ++yes_votes_;
      break;
    case ElectionVote::kDenied:
      ++no_votes_;
      break;
    case ElectionVote::kUnknown:
      return STATUS_FORMAT(InvalidArgument, "Invalid vote: $0", vote);
  }
  *is_duplicate = false;
  return Status::OK();
}

ElectionVote VoteCounter::GetDecision() const {
  if (yes_votes_ >= majority_size_) {
    return ElectionVote::kGranted;
  }
  if (no_votes_ > num_voters_ - majority_size_) {
    return ElectionVote::kDenied;
  }
  return ElectionVote::kUnknown;
}

size_t VoteCounter::GetTotalVotesCounted() const {
  return yes_votes_ + no_votes_;
}

bool VoteCounter::AreAllVotesIn() const {
  return GetTotalVotesCounted() == num_voters_;
}

///////////////////////////////////////////////////
// LeaderElection
///////////////////////////////////////////////////

LeaderElection::LeaderElection(const RaftConfigPB& config,
                               PeerProxyFactory* proxy_factory,
                               const VoteRequestPB& request,
                               std::unique_ptr<VoteCounter> vote_counter,
                               MonoDelta timeout,
                               PreElection preelection,
                               TEST_SuppressVoteRequest suppress_vote_request,
                               ElectionDecisionCallback decision_callback)
    : request_(request),
      result_(preelection, request.candidate_term()),
      vote_counter_(std::move(vote_counter)),
      timeout_(timeout),
      suppress_vote_request_(suppress_vote_request),
      decision_callback_(std::move(decision_callback)) {
  for (const RaftPeerPB& peer : config.peers()) {
    if (request.candidate_uuid() == peer.permanent_uuid()) continue;
    // Only peers with member_type == VOTER are allowed to vote.
    if (peer.member_type() != PeerMemberType::VOTER) {
      LOG(INFO) << "Ignoring peer " << peer.permanent_uuid() << " vote because its member type is "
                << PeerMemberType_Name(peer.member_type());
      continue;
    }

    voting_follower_uuids_.push_back(peer.permanent_uuid());

    auto state = std::make_unique<VoterState>();
    state->proxy = proxy_factory->NewProxy(peer);
    CHECK(voter_state_.emplace(peer.permanent_uuid(), std::move(state)).second);
  }

  // Ensure that the candidate has already voted for itself.
  CHECK_EQ(1, vote_counter_->GetTotalVotesCounted()) << "Candidate must vote for itself first";

  // Ensure that existing votes + future votes add up to the expected total.
  CHECK_EQ(vote_counter_->GetTotalVotesCounted() + voting_follower_uuids_.size(),
           vote_counter_->GetTotalExpectedVotes())
      << "Expected different number of followers. Follower UUIDs: ["
      << yb::ToString(voting_follower_uuids_)
      << "]; RaftConfig: {" << config.ShortDebugString() << "}";
}

LeaderElection::~LeaderElection() {
  std::lock_guard guard(lock_);
  DCHECK(has_responded_); // We must always call the callback exactly once.
  voter_state_.clear();
}

void LeaderElection::Run() {
  VLOG_WITH_PREFIX(1) << "Running leader election.";

  // Check if we have already won the election (relevant if this is a
  // single-node configuration, since we always pre-vote for ourselves).
  CheckForDecision();

  // The rest of the code below is for a typical multi-node configuration.
  for (const std::string& voter_uuid : voting_follower_uuids_) {
    VoterState* state = nullptr;
    {
      std::lock_guard guard(lock_);
      if (result_.decided()) { // Already have result.
        break;
      }
      auto it = voter_state_.find(voter_uuid);
      CHECK(it != voter_state_.end());
      state = it->second.get();
      // Safe to drop the lock because voter_state_ is not mutated outside of
      // the constructor / destructor. We do this to avoid deadlocks below.
    }

    // Send the RPC request.
    LOG_WITH_PREFIX(INFO) << "Requesting vote from peer " << voter_uuid;
    state->rpc.set_timeout(timeout_);

    state->request = request_;
    state->request.set_dest_uuid(voter_uuid);

    LeaderElectionPtr retained_self = this;
    if (!suppress_vote_request_) {
      state->rpc.set_invoke_callback_mode(rpc::InvokeCallbackMode::kThreadPoolHigh);
      state->proxy->RequestConsensusVoteAsync(
          &state->request, &state->response, &state->rpc,
          std::bind(&LeaderElection::VoteResponseRpcCallback, this, voter_uuid, retained_self));
    } else {
      state->response.set_responder_uuid(voter_uuid);
      VoteResponseRpcCallback(voter_uuid, retained_self);
    }
  }
}

void LeaderElection::CheckForDecision() {
  bool to_respond = false;
  {
    std::lock_guard guard(lock_);
    // Check if the vote has been newly decided.
    auto decision = vote_counter_->GetDecision();
    if (!result_.decided() && decision != ElectionVote::kUnknown) {
      LOG_WITH_PREFIX(INFO) << "Election decided. Result: candidate "
                << ((decision == ElectionVote::kGranted) ? "won." : "lost.");
      result_.decision = decision;
      result_.concurrent_election = decision == ElectionVote::kDenied && !result_.preelection &&
                           already_voted_denials_ > 0 && other_denials_ == 0;
    }
    // Check whether to respond. This can happen as a result of either getting
    // a majority vote or of something invalidating the election, like
    // observing a higher term.
    if (result_.decided() && !has_responded_) {
      has_responded_ = true;
      to_respond = true;
    }
  }

  // Respond outside of the lock.
  if (to_respond) {
    // This is thread-safe since result_ is write-once.
    decision_callback_(result_);
  }
}

void LeaderElection::VoteResponseRpcCallback(const std::string& voter_uuid,
                                             const LeaderElectionPtr& self) {
  {
    std::lock_guard guard(lock_);

    if (has_responded_) {
      return;
    }

    auto it = voter_state_.find(voter_uuid);
    CHECK(it != voter_state_.end());
    VoterState* state = it->second.get();

    // Check for RPC errors.
    if (!state->rpc.status().ok()) {
      LOG_WITH_PREFIX(WARNING) << "RPC error from VoteRequest() call to peer " << voter_uuid
                  << ": " << state->rpc.status().ToString();
      RecordVoteUnlocked(voter_uuid, ElectionVote::kDenied);

    // Check for tablet errors.
    } else if (state->response.has_error()) {
      LOG_WITH_PREFIX(WARNING) << "Tablet error from VoteRequest() call to peer "
                   << voter_uuid << ": "
                   << StatusFromPB(state->response.error().status()).ToString();
      ++other_denials_;
      RecordVoteUnlocked(voter_uuid, ElectionVote::kDenied);

    // If the peer changed their IP address, we shouldn't count this vote since
    // our knowledge of the configuration is in an inconsistent state.
    } else if (PREDICT_FALSE(voter_uuid != state->response.responder_uuid())) {
      LOG_WITH_PREFIX(DFATAL) << "Received vote response from peer we thought had UUID "
                  << voter_uuid << ", but its actual UUID is " << state->response.responder_uuid();
      ++other_denials_;
      RecordVoteUnlocked(voter_uuid, ElectionVote::kDenied);

    // Node does not support preelection
    } else if (result_.preelection && !state->response.preelection()) {
      result_.preelections_not_supported_by_uuid = voter_uuid;
      HandleVoteDeniedUnlocked(voter_uuid, *state);

    // Count the granted votes.
    } else if (state->response.vote_granted()) {
      HandleVoteGrantedUnlocked(voter_uuid, *state);

    // Anything else is a denied vote.
    } else {
      HandleVoteDeniedUnlocked(voter_uuid, *state);
    }
  }

  // Check for a decision outside the lock.
  CheckForDecision();
}

void LeaderElection::RecordVoteUnlocked(const std::string& voter_uuid, ElectionVote vote) {
  DCHECK(lock_.is_locked());

  // Record the vote.
  bool duplicate;
  Status s = vote_counter_->RegisterVote(voter_uuid, vote, &duplicate);
  if (!s.ok()) {
    LOG_WITH_PREFIX(WARNING) << "Error registering vote for peer " << voter_uuid
                 << ": " << s.ToString();
    return;
  }
  if (duplicate) {
    // Note: This is DFATAL because at the time of writing we do not support
    // retrying vote requests, so this should be impossible. It may be valid to
    // receive duplicate votes in the future if we implement retry.
    LOG_WITH_PREFIX(DFATAL) << "Duplicate vote received from peer " << voter_uuid;
  }
}

void LeaderElection::HandleHigherTermUnlocked(const string& voter_uuid, const VoterState& state) {
  DCHECK(lock_.is_locked());
  DCHECK_GT(state.response.responder_term(), consensus_term());

  string msg = Substitute("Vote denied by peer $0 with higher term. Message: $1",
                          state.response.responder_uuid(),
                          StatusFromPB(state.response.consensus_error().status()).ToString());
  LOG_WITH_PREFIX(WARNING) << msg;

  if (!result_.decided()) {
    LOG_WITH_PREFIX(INFO) << "Cancelling election due to peer responding with higher term";
    result_.decision = ElectionVote::kDenied;
    result_.higher_term = state.response.responder_term();
    result_.message = msg;
  }
}

void LeaderElection::HandleVoteGrantedUnlocked(const string& voter_uuid, const VoterState& state) {
  DCHECK(lock_.is_locked());
  DCHECK_EQ(state.response.responder_term(), election_term());
  DCHECK(state.response.vote_granted());
  if (!state.response.remaining_leader_lease_duration_ms().empty()) {
    auto now = CoarseMonoClock::Now();
    for (int i = 0; i != state.response.remaining_leader_lease_duration_ms().size(); ++i) {
      result_.old_leader_leases.push_back({
        .holder_uuid = state.response.leader_lease_uuid(i),
        .expiration = now + state.response.remaining_leader_lease_duration_ms(i) * 1ms,
      });
    }
  }

  for (int i = 0; i != state.response.leader_ht_lease_expiration().size(); ++i) {
    result_.old_leader_ht_leases.push_back({
      .holder_uuid = state.response.leader_ht_lease_uuid(i),
      .expiration = state.response.leader_ht_lease_expiration(i),
    });
  }

  LOG_WITH_PREFIX(INFO)
      << "Vote granted by peer " << voter_uuid << ", old leader leases: "
      << AsString(result_.old_leader_leases) << ", old leader ht leases: "
      << AsString(result_.old_leader_ht_leases);

  RecordVoteUnlocked(voter_uuid, ElectionVote::kGranted);
}

void LeaderElection::HandleVoteDeniedUnlocked(const string& voter_uuid, const VoterState& state) {
  DCHECK(lock_.is_locked());
  DCHECK(!state.response.vote_granted());

  // If one of the voters responds with a greater term than our own, and we
  // have not yet triggered the decision callback, it cancels the election.
  if (state.response.responder_term() > consensus_term()) {
    return HandleHigherTermUnlocked(voter_uuid, state);
  }

  LOG_WITH_PREFIX(INFO) << "Vote denied by peer " << voter_uuid << ". Message: "
            << StatusFromPB(state.response.consensus_error().status()).ToString();
  if (state.response.has_consensus_error() &&
      state.response.consensus_error().code() == ConsensusErrorPB::ALREADY_VOTED) {
    ++already_voted_denials_;
  } else {
    ++other_denials_;
  }
  RecordVoteUnlocked(voter_uuid, ElectionVote::kDenied);
}

std::string LeaderElection::LogPrefix() const {
  return Substitute("T $0 P $1 [CANDIDATE]: Term $2 $3election: ",
                    request_.tablet_id(),
                    request_.candidate_uuid(),
                    request_.candidate_term(),
                    (result_.preelection ? "pre-" : ""));
}

} // namespace consensus
} // namespace yb
