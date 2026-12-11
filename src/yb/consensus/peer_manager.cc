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

#include "yb/consensus/peer_manager.h"

#include <mutex>

#include "yb/consensus/consensus_peers.h"
#include "yb/consensus/dormant_raft.h"

#include "yb/gutil/map-util.h"

#include "yb/util/logging.h"
#include "yb/util/threadpool.h"

DECLARE_bool(enable_multi_raft_heartbeat_batcher);

namespace yb {
namespace consensus {

PeerManager::PeerManager(
    const std::string tablet_id,
    const std::string local_uuid,
    PeerProxyFactory* peer_proxy_factory,
    PeerMessageQueue* queue,
    ThreadPoolToken* raft_pool_token,
    consensus::MultiRaftManager* multi_raft_manager,
    DormantRaftManager& dormant_manager)
    : tablet_id_(tablet_id),
      local_uuid_(local_uuid),
      peer_proxy_factory_(peer_proxy_factory),
      queue_(queue),
      raft_pool_token_(raft_pool_token),
      multi_raft_manager_(multi_raft_manager),
      dormant_manager_(dormant_manager) {
}

PeerManager::~PeerManager() {
  Close();
}

void PeerManager::UpdateRaftConfig(const RaftConfigPB& config) {
  VLOG_WITH_PREFIX(1) << "Updating peers from new config: " << config.ShortDebugString();

  std::lock_guard lock(lock_);
  // Create new peers.
  for (const RaftPeerPB& peer_pb : config.peers()) {
    if (peers_.find(peer_pb.permanent_uuid()) != peers_.end()) {
      continue;
    }
    if (peer_pb.permanent_uuid() == local_uuid_) {
      continue;
    }

    VLOG_WITH_PREFIX(1) << "Adding remote peer. Peer: " << peer_pb.ShortDebugString();
    MultiRaftHeartbeatBatcherPtr multi_raft_batcher = nullptr;
    if (multi_raft_manager_) {
      multi_raft_batcher = multi_raft_manager_->AddOrGetBatcher(peer_pb);
    }
    auto remote_peer = Peer::NewRemotePeer(
        peer_pb, tablet_id_, local_uuid_, peer_proxy_factory_->NewProxy(peer_pb), queue_,
        multi_raft_batcher, raft_pool_token_, consensus_, peer_proxy_factory_->messenger(),
        dormant_manager_);
    if (!remote_peer.ok()) {
      LOG_WITH_PREFIX(WARNING)
          << "Failed to create remote peer for " << peer_pb.ShortDebugString() << ": "
          << remote_peer.status();
      return;
    }

    peers_[peer_pb.permanent_uuid()] = std::move(*remote_peer);
  }
}

void PeerManager::SignalRequest(RequestTriggerMode trigger_mode) {
  std::lock_guard lock(lock_);
  for (auto iter = peers_.begin(); iter != peers_.end();) {
    Status s = iter->second->SignalRequest(trigger_mode);
    if (PREDICT_FALSE(s.IsIllegalState())) {
      LOG_WITH_PREFIX(WARNING)
          << "Peer was closed: " << s << ", removing from peers. Peer: "
          << (*iter).second->peer_pb().ShortDebugString();
      iter = peers_.erase(iter);
    } else {
      if (PREDICT_FALSE(!s.ok())) {
        LOG_WITH_PREFIX(WARNING)
            << "Peer " << (*iter).second->peer_pb().ShortDebugString()
            << " failed to send request: " << s;
      }
      iter++;
    }
  }
}

PeerPtr PeerManager::GetPeer(const TabletServerId& peer_uuid) const {
  std::lock_guard lock(lock_);
  return FindPtrOrNull(peers_, peer_uuid);
}

bool PeerManager::EnterDormant(const TabletServerId& peer_uuid, DormantLeaderTablet tablet) {
  auto peer = GetPeer(peer_uuid);
  return peer && peer->EnterDormant(std::move(tablet));
}

void PeerManager::WakeDormantPeers() {
  std::vector<PeerPtr> peers;
  {
    std::lock_guard lock(lock_);
    peers.reserve(peers_.size());
    for (const auto& [uuid, peer] : peers_) {
      peers.push_back(peer);
    }
  }
  for (const auto& peer : peers) {
    peer->Wake();
  }
}

void PeerManager::CloseDormancy() {
  std::vector<PeerPtr> peers;
  {
    std::lock_guard lock(lock_);
    peers.reserve(peers_.size());
    for (const auto& [uuid, peer] : peers_) {
      peers.push_back(peer);
    }
  }
  for (const auto& peer : peers) {
    peer->CloseDormancy();
  }
}

void PeerManager::WakeDormantPeer(const TabletServerId& peer_uuid) {
  auto peer = GetPeer(peer_uuid);
  if (peer) {
    peer->Wake();
  }
}

void PeerManager::Close() {
  PeersMap peers;
  {
    std::lock_guard lock(lock_);
    peers.swap(peers_);
  }
  for (const auto& [uuid, peer] : peers) {
    peer->Close();
  }
}

void PeerManager::ClosePeersNotInConfig(const RaftConfigPB& config) {
  std::unordered_map<std::string, RaftPeerPB> peers_in_config;
  for (const RaftPeerPB &peer_pb : config.peers()) {
    InsertOrDie(&peers_in_config, peer_pb.permanent_uuid(), peer_pb);
  }

  std::vector<PeerPtr> to_close;
  {
    std::lock_guard lock(lock_);
    for (auto iter = peers_.begin(); iter != peers_.end();) {
      auto peer = iter->second.get();

      if (peer->peer_pb().permanent_uuid() == local_uuid_) {
        continue;
      }

      auto it = peers_in_config.find(peer->peer_pb().permanent_uuid());
      if (it == peers_in_config.end() ||
          it->second.member_type() != peer->peer_pb().member_type()) {
        to_close.push_back(std::move(iter->second));
        iter = peers_.erase(iter);
      } else {
        iter++;
      }
    }
  }
  for (const auto& peer : to_close) {
    peer->Close();
  }
}

void PeerManager::DumpToHtml(std::ostream& out) const {
  out << "<h2>Peer Manager</h2>" << std::endl;
  out << "<ul>" << std::endl;
  std::lock_guard lock(lock_);
  for (const auto& entry : peers_) {
    out << "<li>" << std::endl;
    entry.second->DumpToHtml(out);
    out << "</li>" << std::endl;
  }
  out << "</ul>" << std::endl;
}

std::string PeerManager::LogPrefix() const {
  return MakeTabletLogPrefix(tablet_id_, local_uuid_);
}

} // namespace consensus
} // namespace yb
