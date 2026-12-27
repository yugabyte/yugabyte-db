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

#include "yb/master/cdc_table_sys_catalog_pollers.h"

#include <algorithm>

#include "yb/util/flags.h"
#include "yb/util/hash_util.h"
#include "yb/util/logging.h"

DEFINE_RUNTIME_int32(cdc_table_sys_catalog_poller_heartbeat_timeout_ms, 5000,
    "The time without a heartbeat after which the master moves the pollers of the sys catalog "
    "tablet of the CDC table off a tserver, rather than wait for "
    "tserver_unresponsive_timeout_ms. A tserver gets such a poller anew only if its last heartbeat "
    "is within half of this time.");

DEFINE_RUNTIME_int32(cdc_table_sys_catalog_poller_request_timeout_ms, 120000,
    "The time without a GetChanges request from the poller of the sys catalog tablet of a database "
    "with a CDC table after which the master moves that poller to another tserver, although its "
    "tserver heartbeats. Has to be longer than the longest delay between two tries of a poller, "
    "see replication_failure_delay_exponent. Doubled with each move in a row.");

namespace yb::master {

namespace {

constexpr int kMaxTimeoutMultiplier = 16;

uint64_t Weight(const xrepl::StreamId& stream_id, const std::string& ts_uuid) {
  return HashUtil::MurmurHash2_64(stream_id.ToString() + ts_uuid, /* seed= */ 0);
}

}  // namespace

MonoDelta CdcTableSysCatalogPollers::RequestTimeout(const Poller& poller) {
  return MonoDelta::FromMilliseconds(FLAGS_cdc_table_sys_catalog_poller_request_timeout_ms) *
         poller.timeout_multiplier;
}

std::string CdcTableSysCatalogPollers::Choose(
    const xrepl::StreamId& stream_id, const std::vector<Candidate>& candidates, MonoTime now) {
  if (candidates.empty()) {
    const auto it = pollers_.find(stream_id);
    return it != pollers_.end() ? it->second.ts_uuid : std::string();
  }
  auto& poller = pollers_[stream_id];
  const auto heartbeat_timeout =
      MonoDelta::FromMilliseconds(FLAGS_cdc_table_sys_catalog_poller_heartbeat_timeout_ms);

  const auto uuids_of = [&candidates](const auto& filter) {
    std::set<std::string> result;
    for (const auto& candidate : candidates) {
      if (filter(candidate)) {
        result.insert(candidate.ts_uuid);
      }
    }
    return result;
  };
  // The current one has twice the leeway on its heartbeats, so that a late heartbeat does not move
  // the poller back and forth.
  auto usable = uuids_of([&](const Candidate& candidate) {
    return candidate.is_eligible &&
           candidate.time_since_heartbeat <
               (candidate.ts_uuid == poller.ts_uuid ? heartbeat_timeout : heartbeat_timeout / 2);
  });
  // Right after this master becomes the leader, no tserver has heartbeated to it yet.
  if (usable.empty()) {
    usable = uuids_of([](const Candidate& candidate) { return candidate.is_eligible; });
  }
  // Rather a poor home than none: without a poller, the database has no CDC safe time.
  if (usable.empty()) {
    usable = uuids_of([](const Candidate&) { return true; });
  }

  const bool is_silent =
      !poller.ts_uuid.empty() &&
      now - (poller.last_request_at ? poller.last_request_at : poller.assigned_at) >=
          RequestTimeout(poller);
  if (!is_silent && usable.contains(poller.ts_uuid)) {
    return poller.ts_uuid;
  }

  if (is_silent) {
    poller.silent_ts_uuids.insert(poller.ts_uuid);
    poller.timeout_multiplier = std::min(poller.timeout_multiplier * 2, kMaxTimeoutMultiplier);
  }
  const auto choose_from = [&](const std::set<std::string>& excluded) {
    std::string chosen;
    for (const auto& ts_uuid : usable) {
      if (!excluded.contains(ts_uuid) &&
          (chosen.empty() || Weight(stream_id, ts_uuid) > Weight(stream_id, chosen))) {
        chosen = ts_uuid;
      }
    }
    return chosen;
  };
  auto chosen = choose_from(poller.silent_ts_uuids);
  if (chosen.empty()) {
    // Each has had its turn. They start over, the last one last.
    poller.silent_ts_uuids = {poller.ts_uuid};
    chosen = choose_from(poller.silent_ts_uuids);
  }
  if (chosen.empty()) {
    // There is no other.
    chosen = poller.ts_uuid;
  }
  if (is_silent) {
    LOG(WARNING) << "Tserver " << poller.ts_uuid << " has not polled the sys catalog tablet for "
                 << "internal stream " << stream_id << " since "
                 << (poller.last_request_at ? "its last request, " : "it was told to, ")
                 << now - (poller.last_request_at ? poller.last_request_at : poller.assigned_at)
                 << " ago";
  }
  poller.ts_uuid = chosen;
  poller.assigned_at = now;
  poller.last_request_at = MonoTime();
  return chosen;
}

void CdcTableSysCatalogPollers::RequestReceived(
    const xrepl::StreamId& stream_id, const std::string& ts_uuid, MonoTime now) {
  const auto it = pollers_.find(stream_id);
  // From a tserver that has yet to be told that the poller has moved.
  if (it == pollers_.end() || it->second.ts_uuid != ts_uuid) {
    return;
  }
  auto& poller = it->second;
  poller.last_request_at = now;
  if (now - poller.assigned_at >= RequestTimeout(poller)) {
    poller.timeout_multiplier = 1;
    poller.silent_ts_uuids.clear();
  }
}

}  // namespace yb::master
