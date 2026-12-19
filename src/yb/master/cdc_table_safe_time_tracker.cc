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

#include "yb/master/cdc_table_safe_time_tracker.h"

#include <algorithm>
#include <unordered_set>

#include "yb/master/sys_catalog_constants.h"

#include "yb/util/logging.h"

namespace yb::master {

std::optional<uint64_t> CdcTableSafeTimeTracker::ProcessReport(
    const std::string& ts_uuid, int64_t instance_seqno,
    const cdc::CdcTableSafeTimeReportPB& report) {
  SafeTimes safe_times;
  std::unordered_map<xrepl::StreamId, std::vector<TabletId>> tablets;
  std::unordered_map<NamespaceId, HybridTime> handed_out_safe_times;
  for (const auto& [namespace_id, safe_time] : report.namespace_safe_times()) {
    handed_out_safe_times.emplace(namespace_id, HybridTime(safe_time));
  }
  for (const auto& stream : report.streams()) {
    auto stream_id = xrepl::StreamId::FromString(stream.stream_id());
    if (!stream_id.ok()) {
      LOG(DFATAL) << "Invalid stream id in the CDC table safe time report of tserver " << ts_uuid
                  << ": " << stream.stream_id();
      continue;
    }
    safe_times[*stream_id] = HybridTime(stream.safe_time());
    if (report.has_tablets()) {
      tablets[*stream_id].assign(stream.tablet_ids().begin(), stream.tablet_ids().end());
    }
  }

  auto& entry = reports_[ts_uuid];
  if (report.has_tablets()) {
    entry = TserverReport{
        .instance_seqno = instance_seqno,
        .cover_seqno = report.cover_seqno(),
        .tablets = std::move(tablets),
        .safe_times = std::move(safe_times),
        .handed_out_safe_times = std::move(handed_out_safe_times),
    };
    return entry.cover_seqno;
  }
  if (entry.tablets && entry.instance_seqno == instance_seqno &&
      entry.cover_seqno == report.cover_seqno()) {
    entry.safe_times = std::move(safe_times);
    entry.handed_out_safe_times = std::move(handed_out_safe_times);
    return entry.cover_seqno;
  }
  // Tablets this master does not know, after a master leader change for one. The tserver sends
  // them with its next report.
  VLOG(1) << "CDC table safe time report of tserver " << ts_uuid << " without the tablets of "
          << "cover_seqno " << report.cover_seqno();
  entry = TserverReport{
      .instance_seqno = instance_seqno,
      .cover_seqno = report.cover_seqno(),
      .tablets = std::nullopt,
      .safe_times = {},
      .handed_out_safe_times = std::move(handed_out_safe_times),
  };
  return std::nullopt;
}

std::unordered_map<NamespaceId, HybridTime> CdcTableSafeTimeTracker::MaxHandedOutSafeTimes()
    const {
  std::unordered_map<NamespaceId, HybridTime> result;
  for (const auto& [_, report] : reports_) {
    for (const auto& [namespace_id, safe_time] : report.handed_out_safe_times) {
      auto [it, inserted] = result.try_emplace(namespace_id, safe_time);
      if (!inserted) {
        it->second = std::max(it->second, safe_time);
      }
    }
  }
  return result;
}

void CdcTableSafeTimeTracker::RemoveTservers(
    const std::function<bool(const std::string& ts_uuid)>& keep_tserver) {
  std::erase_if(reports_, [&keep_tserver](const auto& entry) {
    return !keep_tserver(entry.first);
  });
}

CdcTableSafeTimeTracker::SafeTimes CdcTableSafeTimeTracker::Compute(
    const cdc::CdcTablePollerRegistryPB& registry) const {
  // By stream and tablet, the highest safe time of the reports that cover the tablet.
  std::unordered_map<xrepl::StreamId, std::unordered_map<TabletId, HybridTime>> covered_tablets;
  for (const auto& [ts_uuid, report] : reports_) {
    if (!report.tablets) {
      VLOG(1) << "Holding the CDC safe times: tserver " << ts_uuid << " has not sent the tablets "
              << "of cover_seqno " << report.cover_seqno;
      return {};
    }
    for (const auto& [stream_id, tablet_ids] : *report.tablets) {
      const auto safe_time_it = report.safe_times.find(stream_id);
      if (safe_time_it == report.safe_times.end()) {
        // The tserver sends a safe time for each stream of its tablets. Without it, the tablets
        // are left uncovered.
        LOG(DFATAL) << "Tserver " << ts_uuid << " reported tablets of stream " << stream_id
                    << " without a safe time";
        continue;
      }
      auto& stream_tablets = covered_tablets[stream_id];
      for (const auto& tablet_id : tablet_ids) {
        auto [it, inserted] = stream_tablets.try_emplace(tablet_id, safe_time_it->second);
        if (!inserted) {
          it->second = std::max(it->second, safe_time_it->second);
        }
      }
    }
  }

  SafeTimes result;
  for (const auto& stream : registry.streams()) {
    auto stream_id = xrepl::StreamId::FromString(stream.stream_id());
    if (!stream_id.ok()) {
      LOG(DFATAL) << "Invalid stream id in the CDC table poller registry: " << stream.stream_id();
      continue;
    }
    const auto covered_it = covered_tablets.find(*stream_id);
    if (covered_it == covered_tablets.end()) {
      continue;
    }
    const auto& covered = covered_it->second;
    std::optional<HybridTime> safe_time;
    const auto add_tablet = [&covered, &safe_time](const TabletId& tablet_id) {
      const auto it = covered.find(tablet_id);
      if (it == covered.end()) {
        return false;
      }
      safe_time = safe_time ? std::min(*safe_time, it->second) : it->second;
      return true;
    };
    if (!std::ranges::all_of(stream.tablet_ids(), add_tablet)) {
      continue;
    }
    if (stream.poll_sys_catalog() && !add_tablet(kSysCatalogTabletId)) {
      continue;
    }
    if (!safe_time) {
      // Nothing to cover: the lowest of what the reports have for the stream.
      for (const auto& [_, tablet_safe_time] : covered) {
        safe_time = safe_time ? std::min(*safe_time, tablet_safe_time) : tablet_safe_time;
      }
    }
    if (safe_time) {
      result[*stream_id] = *safe_time;
    }
  }
  return result;
}

CdcTableSafeTimeTracker::SafeTimes CdcTableSafeTimeTracker::MaxReportedSafeTimes() const {
  SafeTimes result;
  for (const auto& [_, report] : reports_) {
    if (!report.tablets) {
      continue;
    }
    for (const auto& [stream_id, tablet_ids] : *report.tablets) {
      const auto safe_time_it = report.safe_times.find(stream_id);
      if (tablet_ids.empty() || safe_time_it == report.safe_times.end()) {
        continue;
      }
      auto [it, inserted] = result.try_emplace(stream_id, safe_time_it->second);
      if (!inserted) {
        it->second = std::max(it->second, safe_time_it->second);
      }
    }
  }
  return result;
}

std::unordered_map<xrepl::StreamId, std::vector<TabletId>>
CdcTableSafeTimeTracker::TEST_CoveredTablets() const {
  std::unordered_map<xrepl::StreamId, std::vector<TabletId>> result;
  for (const auto& [_, report] : reports_) {
    if (!report.tablets) {
      continue;
    }
    for (const auto& [stream_id, tablet_ids] : *report.tablets) {
      auto& stream_tablets = result[stream_id];
      stream_tablets.insert(stream_tablets.end(), tablet_ids.begin(), tablet_ids.end());
    }
  }
  return result;
}

}  // namespace yb::master
