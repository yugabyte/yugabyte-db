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

#include <set>
#include <string>
#include <unordered_map>
#include <vector>

#include "yb/cdc/xrepl_types.h"

#include "yb/util/monotime.h"

namespace yb::master {

// Chooses the tserver that polls the sys catalog tablet for each internal stream: the tablet has no
// leader on a tserver. The catalog safe time of the database, and so its CDC safe time, waits on
// that poller. Not thread safe.
//
// The streams are spread over the tservers by a hash, so a tserver that fails holds up only some of
// the databases. A poller stays where it is until its tserver should not have it any more, or until
// its requests stop: a tserver can heartbeat while its pollers are stuck. While a poller moves,
// both tservers can poll for the stream, which is safe: see CdcsdkManager::ApplyCatalogChanges.
class CdcTableSysCatalogPollers {
 public:
  // A live tserver.
  struct Candidate {
    std::string ts_uuid;
    MonoDelta time_since_heartbeat;
    // Whether it is in the primary cluster and is not being drained.
    bool is_eligible = false;
  };

  // Returns the tserver that is to poll for the stream from now on, or an empty string if there has
  // been no candidate yet.
  std::string Choose(
      const xrepl::StreamId& stream_id, const std::vector<Candidate>& candidates, MonoTime now);

  // The tserver has asked for changes of the sys catalog tablet, whatever came of it. A request
  // that fails counts too: another tserver would ask the same master the same thing.
  void RequestReceived(const xrepl::StreamId& stream_id, const std::string& ts_uuid, MonoTime now);

  void Remove(const xrepl::StreamId& stream_id) { pollers_.erase(stream_id); }

  void Clear() { pollers_.clear(); }

 private:
  struct Poller {
    std::string ts_uuid;
    MonoTime assigned_at;
    // Of ts_uuid, since assigned_at.
    MonoTime last_request_at;
    // How often cdc_table_sys_catalog_poller_request_timeout_ms has to pass without a request for
    // the poller to move. Doubled by each such move: if no tserver gets through, moving does not
    // help.
    int timeout_multiplier = 1;
    // The tservers that the poller left for that reason since a tserver last did well.
    std::set<std::string> silent_ts_uuids;
  };

  static MonoDelta RequestTimeout(const Poller& poller);

  std::unordered_map<xrepl::StreamId, Poller> pollers_;
};

}  // namespace yb::master
