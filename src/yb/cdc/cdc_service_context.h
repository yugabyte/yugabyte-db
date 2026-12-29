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

#include "yb/cdc/xrepl_types.h"

#include "yb/common/entity_ids_types.h"

#include "yb/tablet/tablet_fwd.h"

#include "yb/util/net/net_util.h"
#include "yb/util/status.h"

namespace yb {
class Cgroup;
namespace cdc {

class GetChangesResponsePB;

class CDCServiceContext {
 public:
  // Lookup the given tablet peer by its ID. Returns nullptr if the tablet is not found.
  virtual tablet::TabletPeerPtr LookupTablet(const TabletId& tablet_id) const = 0;

  // Lookup the given tablet peer by its ID.
  // Returns NotFound error if the tablet is not found.
  virtual Result<tablet::TabletPeerPtr> GetTablet(const TabletId& tablet_id) const = 0;

  // Lookup the given tablet peer by its ID.
  // Returns NotFound error if the tablet is not found.
  // Returns IllegalState if the tablet cannot serve requests.
  virtual Result<tablet::TabletPeerPtr> GetServingTablet(const TabletId& tablet_id) const = 0;

  // Returns permanent UUID of this instance.
  virtual const std::string& permanent_uuid() const = 0;

  virtual Result<uint32> GetAutoFlagsConfigVersion() const = 0;

  // Returns the HostPort for RPC connections to the local server.
  // Uses DesiredHostPort logic with the local server's cloud info to ensure
  // endpoint verification succeeds with DNS-based server addresses.
  virtual Result<HostPort> GetDesiredHostPortForLocal() const = 0;

  // Whether each local peer should update its own retention barriers independently.
  // When false, the leader propagates retention barriers to all peers.
  virtual bool ShouldLocalPeerUpdateOwnBarriers() const = 0;

  // Called with a GetChanges response for the sys catalog tablet before it is sent, when the
  // changes of streams are written to CDC tables. The master acts on the changes to the
  // publications in it, see master::CdcsdkManager::ProcessSysCatalogChanges. A failure fails the
  // GetChanges call.
  virtual Status ProcessCdcTableSysCatalogChanges(
      const xrepl::StreamId& stream_id, const GetChangesResponsePB& resp,
      CoarseTimePoint deadline) {
    return Status::OK();
  }

  // Called when a CDC table poller on the tserver asks for changes of the sys catalog tablet,
  // before anything can fail the request. See master::CdcsdkManager::SysCatalogPolled.
  virtual void CdcTableSysCatalogPolled(
      const xrepl::StreamId& stream_id, const std::string& ts_uuid) {}

  // Fails if this server knows that the replication slot, which is streamed from a CDC table, has
  // been invalidated.
  virtual Status CheckCdcTableSlotNotInvalidated(const xrepl::StreamId& stream_id) const {
    return Status::OK();
  }

#ifdef __linux__
  // Returns the system-high cgroup for moving latency-sensitive threads into.
  // Returns nullptr when QoS cgroup management is not enabled.
  virtual Cgroup* SystemHighCgroup() const { return nullptr; }
#endif

  virtual ~CDCServiceContext() = default;
};

} // namespace cdc
} // namespace yb
