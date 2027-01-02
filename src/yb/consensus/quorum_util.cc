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

#include "yb/consensus/quorum_util.h"

#include <set>
#include <string>

#include "yb/common/wire_protocol.h"

#include "yb/consensus/consensus_meta.h"
#include "yb/consensus/consensus.pb.h"

#include "yb/gutil/map-util.h"

#include "yb/util/format.h"
#include "yb/util/net/net_util.h"
#include "yb/util/status.h"

namespace yb {
namespace consensus {

using google::protobuf::RepeatedPtrField;
using std::string;

Status GetRaftConfigMember(const RaftConfigPB& config,
                           const std::string& uuid,
                           RaftPeerPB* peer_pb) {
  for (const RaftPeerPB& peer : config.peers()) {
    if (peer.permanent_uuid() == uuid) {
      *peer_pb = peer;
      return Status::OK();
    }
  }
  return STATUS(NotFound, Format("Peer with uuid $0 not found in consensus config { $1 }",
                                 uuid, config.ShortDebugString()));
}

Status GetMutableRaftConfigMember(RaftConfigPB* config,
                                  const std::string& uuid,
                                  RaftPeerPB** peer_pb) {
  for (int i = 0; i < config->peers_size(); ++i) {
    auto peer = config->mutable_peers(i);
    if (peer->permanent_uuid() == uuid) {
      *peer_pb = peer;
      return Status::OK();
    }
  }
  return STATUS(NotFound, Format("Peer with uuid $0 not found in consensus config", uuid));
}

Status GetRaftConfigLeader(const ConsensusStatePB& cstate, RaftPeerPB* peer_pb) {
  if (!cstate.has_leader_uuid() || cstate.leader_uuid().empty()) {
    return STATUS(NotFound, "Consensus config has no leader");
  }
  return GetRaftConfigMember(cstate.config(), cstate.leader_uuid(), peer_pb);
}

Status GetHostPortFromConfig(const RaftConfigPB& config, const std::string& uuid,
                             const CloudInfoPB& from, HostPort* hp) {
  if (!hp) {
    return STATUS(InvalidArgument, "Need a non-null hostport.");
  }
  for (const RaftPeerPB& peer : config.peers()) {
    if (peer.permanent_uuid() == uuid) {
      *hp = HostPortFromPB(DesiredHostPort(peer, from));
      return Status::OK();
    }
  }
  return STATUS(NotFound, Format("Consensus config did not find $0.", uuid));
}

bool RemoveFromRaftConfig(RaftConfigPB* config, const ChangeConfigRequestPB& req) {
  RepeatedPtrField<RaftPeerPB> modified_peers;
  bool removed = false;
  bool use_host = req.has_use_host() && req.use_host();
  const HostPortPB* hp = nullptr;
  if (use_host) {
    if (req.server().last_known_private_addr().size() != 1) {
      LOG(WARNING) << "Remove from raft config with invalid host specified: "
                << req.server().ShortDebugString();
      return false;
    }
    hp = &req.server().last_known_private_addr()[0];
    LOG(INFO) << "Using host/port " << hp->ShortDebugString() << " instead of UUID";
  }
  const std::string& uuid = req.server().permanent_uuid();
  for (const RaftPeerPB& peer : config->peers()) {
    bool matches;
    if (use_host) {
      matches = HasHostPortPB(peer.last_known_private_addr(), *hp) ||
                HasHostPortPB(peer.last_known_broadcast_addr(), *hp);
    } else {
      matches = peer.permanent_uuid() == uuid;
    }
    if (matches) {
      removed = true;
      continue;
    }
    *modified_peers.Add() = peer;
  }
  if (!removed) return false;
  config->mutable_peers()->Swap(&modified_peers);
  return true;
}

size_t CountVoters(const RaftConfigPB& config) {
  return CountMemberType(config, PeerMemberType::VOTER);
}

size_t CountVotersInTransition(const RaftConfigPB& config) {
  return CountMemberType(config, PeerMemberType::PRE_VOTER);
}

size_t CountServersInTransition(const RaftConfigPB& config, const string& ignore_uuid) {
  return CountMemberType(config, PeerMemberType::PRE_VOTER, ignore_uuid) +
         CountMemberType(config, PeerMemberType::PRE_OBSERVER, ignore_uuid);
}

size_t CountMemberType(const RaftConfigPB& config, const PeerMemberType member_type,
                       const string& ignore_uuid) {
  size_t count = 0;
  for (const RaftPeerPB& peer : config.peers()) {
    if (peer.member_type() == member_type && peer.permanent_uuid() != ignore_uuid) {
      count++;
    }
  }
  return count;
}

size_t MajoritySize(size_t num_voters) {
  DCHECK_GE(num_voters, 1);
  return (num_voters / 2) + 1;
}

PeerMemberType GetConsensusMemberType(const std::string& permanent_uuid,
                                      const ConsensusStatePB& cstate) {
  for (const RaftPeerPB& peer : cstate.config().peers()) {
    if (peer.permanent_uuid() == permanent_uuid) {
      return peer.member_type();
    }
  }
  return PeerMemberType::UNKNOWN_MEMBER_TYPE;
}

Status VerifyRaftConfig(const RaftConfigPB& config, RaftConfigState type) {
  std::set<string> uuids;
  if (config.peers_size() == 0) {
    return STATUS(IllegalState,
        Format("RaftConfig must have at least one peer. RaftConfig: $0",
               config.ShortDebugString()));
  }

  if (type == COMMITTED_QUORUM) {
    // Committed configurations must have 'opid_index' populated.
    if (!config.has_committed_op_index()) {
      return STATUS(IllegalState,
          Format("Committed configs must have opid_index set. RaftConfig: $0",
                 config.ShortDebugString()));
    }
  } else if (type == UNCOMMITTED_QUORUM) {
    // Uncommitted configurations must *not* have 'opid_index' populated.
    if (config.has_committed_op_index()) {
      return STATUS(IllegalState,
          Format("Uncommitted configs must not have opid_index set. RaftConfig: $0",
                 config.ShortDebugString()));
    }
  }

  int num_peers = config.peers_size();
  for (const RaftPeerPB& peer : config.peers()) {
    if (!peer.has_permanent_uuid() || peer.permanent_uuid() == "") {
      return STATUS(IllegalState, Format("One peer didn't have an uuid or had the empty"
          " string. RaftConfig: $0", config.ShortDebugString()));
    }
    if (ContainsKey(uuids, peer.permanent_uuid())) {
      return STATUS(IllegalState,
          Format("Found multiple peers with uuid: $0. RaftConfig: $1",
                 peer.permanent_uuid(), config.ShortDebugString()));
    }
    uuids.insert(peer.permanent_uuid());

    if (num_peers > 1 && peer.last_known_private_addr().empty()) {
      return STATUS(IllegalState,
          Format("Peer: $0 has no address. RaftConfig: $1",
                 peer.permanent_uuid(), config.ShortDebugString()));
    }
    if (!peer.has_member_type()) {
      return STATUS(IllegalState,
          Format("Peer: $0 has no member type set. RaftConfig: $1", peer.permanent_uuid(),
                 config.ShortDebugString()));
    }
  }

  return Status::OK();
}

Status VerifyConsensusState(const ConsensusStatePB& cstate, RaftConfigState type) {
  if (!cstate.has_current_term()) {
    return STATUS(IllegalState, "ConsensusStatePB missing current_term", cstate.ShortDebugString());
  }
  if (!cstate.has_config()) {
    return STATUS(IllegalState, "ConsensusStatePB missing config", cstate.ShortDebugString());
  }
  RETURN_NOT_OK(VerifyRaftConfig(cstate.config(), type));

  if (cstate.has_leader_uuid() && !cstate.leader_uuid().empty()) {
    if (!IsRaftConfigVoter(cstate.leader_uuid(), cstate.config())) {
      return STATUS(IllegalState,
          Format("Leader with UUID $0 is not a VOTER in the config! Consensus state: $1",
                 cstate.leader_uuid(), cstate.ShortDebugString()));
    }
  }

  return Status::OK();
}

bool MayConfigOpBePending(
    const OpId& config_op_id, int64_t last_known_current_term,
    std::optional<int64_t> last_known_committed_config_op_index) {
  // All ops up to a committed index are either committed or overwritten.
  // We assume that an op of an older term was abandoned. This is not guaranteed: a new leader that
  // has this op in its log commits it together with its NO_OP.
  return config_op_id.is_valid_not_empty() && config_op_id.term >= last_known_current_term &&
         (!last_known_committed_config_op_index ||
          config_op_id.index > *last_known_committed_config_op_index);
}

} // namespace consensus
}  // namespace yb
