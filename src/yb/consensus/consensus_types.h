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

#include "yb/common/hybrid_time.h"

#include "yb/consensus/consensus_fwd.h"

#include "yb/util/monotime.h"

namespace yb {

namespace consensus {

struct ConsensusOptions {
  std::string tablet_id;
};

// One UpdateConsensus request to a peer, as built by PeerMessageQueue::RequestForPeer.
struct PeerRequestInfo {
  // In: nonzero for a request sent while earlier ones to the peer are still in flight. It carries
  // the operations from this index on, and none at all if the queue has nothing past it or the
  // peer is not in a state where it can accept such a request.
  int64_t pipelined_from_index = 0;

  // Out: one past the last operation the request covers.
  int64_t next_index = 0;

  // Out: the lease expirations the request grants. Only its own reply confirms them.
  CoarseTimePoint leader_lease_expiration;
  MicrosTime ht_lease_expiration = HybridTime::kMin.GetPhysicalValueMicros();

  // Set by ResponseFromPeer when the reply is a success that acknowledges everything the request
  // covered.
  bool fully_acked = false;
};

// Return value for GetFollowerCommunicationTimes.
struct FollowerCommunicationTime {
  std::string peer_uuid;
  MonoTime last_successful_communication;

  explicit FollowerCommunicationTime(std::string peer_uuid, MonoTime last_successful_communication)
      : peer_uuid(peer_uuid), last_successful_communication(last_successful_communication) {}
};

} // namespace consensus
} // namespace yb
