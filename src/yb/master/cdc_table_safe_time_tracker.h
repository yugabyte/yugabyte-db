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

#include <functional>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

#include "yb/cdc/cdc_consumer.pb.h"
#include "yb/cdc/xrepl_types.h"

#include "yb/common/entity_ids_types.h"
#include "yb/common/hybrid_time.h"

namespace yb::master {

// Computes the CDC safe time of each internal stream from the reports that the tservers send with
// their heartbeats, see CdcTableSafeTimeReportPB. Not thread safe.
//
// A tablet that a report covers is in the CDC table up to the safe time of the report for the
// stream, and up to the highest such time when several reports cover it. The CDC safe time of a
// stream is the minimum of these over its tablets in the registry, once each of them is covered.
// Otherwise there is none: a tablet that no report covers may be behind all of them. A report
// covers its tablets for as long as it is the latest from its tserver, also once the tablets have
// other leaders: every change of a tablet that commits at or before the safe time of its poller is
// in the CDC table, so a safe time from any earlier report is still a lower bound. A tserver that
// stops, and is not yet taken for dead, holds back no tablet that a new leader covers.
class CdcTableSafeTimeTracker {
 public:
  using SafeTimes = std::unordered_map<xrepl::StreamId, HybridTime>;

  // Takes the report of a tserver, which replaces its earlier ones. Returns the cover_seqno whose
  // tablets the tracker holds for the tserver, for the tserver to stop sending them, or nullopt.
  std::optional<uint64_t> ProcessReport(
      const std::string& ts_uuid, int64_t instance_seqno,
      const cdc::CdcTableSafeTimeReportPB& report);

  // Drops the reports of the tservers that keep_tserver returns false for. A tserver that is no
  // longer alive has its last safe times held back for good, and its tablets have new leaders.
  void RemoveTservers(const std::function<bool(const std::string& ts_uuid)>& keep_tserver);

  void Clear() { reports_.clear(); }

  bool HasReportOf(const std::string& ts_uuid) const { return reports_.contains(ts_uuid); }

  // By namespace, the highest of the CDC safe times that the tservers reported handing out.
  std::unordered_map<NamespaceId, HybridTime> MaxHandedOutSafeTimes() const;

  // The CDC safe times of the streams of the registry that every report covers in full. The
  // registry has to be read after the reports were taken: a tablet added to it since would not be
  // looked for. The CDC safe time of a database cannot get past the commit time of a change to the
  // catalog before the registry has the tablets that the change brought into a scope, see
  // CdcsdkManager::ProcessSysCatalogChanges.
  SafeTimes Compute(const cdc::CdcTablePollerRegistryPB& registry) const;

  // By stream, the highest safe time of the reports that cover tablets of it: how far its most
  // caught up tablets can be. Not below the CDC safe time of a stream that has one.
  SafeTimes MaxReportedSafeTimes() const;

  // By stream, the tablets that the reports cover.
  std::unordered_map<xrepl::StreamId, std::vector<TabletId>> TEST_CoveredTablets() const;

 private:
  struct TserverReport {
    int64_t instance_seqno = 0;
    uint64_t cover_seqno = 0;
    // The tablets of cover_seqno, by stream. Unset while unknown, which holds back every stream:
    // they can be the tablets of any of them.
    std::optional<std::unordered_map<xrepl::StreamId, std::vector<TabletId>>> tablets;
    SafeTimes safe_times;
    std::unordered_map<NamespaceId, HybridTime> handed_out_safe_times;
  };

  // By tserver UUID.
  std::unordered_map<std::string, TserverReport> reports_;
};

}  // namespace yb::master
