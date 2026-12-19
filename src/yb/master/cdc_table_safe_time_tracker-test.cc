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

#include <string>
#include <vector>

#include <gtest/gtest.h>

#include "yb/master/cdc_table_safe_time_tracker.h"
#include "yb/master/sys_catalog_constants.h"

#include "yb/util/test_util.h"

namespace yb::master {

namespace {

struct StreamReport {
  xrepl::StreamId stream_id;
  uint64_t safe_time;
  std::vector<TabletId> tablet_ids;
};

cdc::CdcTableSafeTimeReportPB MakeReport(
    uint64_t cover_seqno, bool has_tablets, const std::vector<StreamReport>& streams) {
  cdc::CdcTableSafeTimeReportPB report;
  report.set_cover_seqno(cover_seqno);
  report.set_has_tablets(has_tablets);
  for (const auto& entry : streams) {
    auto* stream = report.add_streams();
    stream->set_stream_id(entry.stream_id.ToString());
    stream->set_safe_time(entry.safe_time);
    if (has_tablets) {
      for (const auto& tablet_id : entry.tablet_ids) {
        stream->add_tablet_ids(tablet_id);
      }
    }
  }
  return report;
}

cdc::CdcTableStreamEntryPB* AddStream(
    cdc::CdcTablePollerRegistryPB* registry, const xrepl::StreamId& stream_id,
    const std::vector<TabletId>& tablet_ids, bool poll_sys_catalog) {
  auto* stream = registry->add_streams();
  stream->set_stream_id(stream_id.ToString());
  stream->set_namespace_id("namespace_" + stream_id.ToString());
  for (const auto& tablet_id : tablet_ids) {
    stream->add_tablet_ids(tablet_id);
  }
  stream->set_poll_sys_catalog(poll_sys_catalog);
  return stream;
}

std::optional<HybridTime> SafeTimeOf(
    const CdcTableSafeTimeTracker::SafeTimes& safe_times, const xrepl::StreamId& stream_id) {
  const auto it = safe_times.find(stream_id);
  return it == safe_times.end() ? std::nullopt : std::make_optional(it->second);
}

}  // namespace

class CdcTableSafeTimeTrackerTest : public YBTest {
 protected:
  const xrepl::StreamId stream1_ = xrepl::StreamId::GenerateRandom();
  const xrepl::StreamId stream2_ = xrepl::StreamId::GenerateRandom();
  CdcTableSafeTimeTracker tracker_;
};

// The CDC safe time is the minimum over the tablets once every tablet of the stream is covered,
// the sys catalog tablet included.
TEST_F(CdcTableSafeTimeTrackerTest, MinimumOnceEveryTabletIsCovered) {
  cdc::CdcTablePollerRegistryPB registry;
  AddStream(&registry, stream1_, {"t1", "t2", "t3"}, true /* poll_sys_catalog */);

  ASSERT_EQ(tracker_.ProcessReport("ts1", 1, MakeReport(1, true, {{stream1_, 100, {"t1"}}})), 1);
  ASSERT_EQ(
      tracker_.ProcessReport(
          "ts2", 1, MakeReport(1, true, {{stream1_, 50, {"t2", kSysCatalogTabletId}}})),
      1);
  // t3 is in no report.
  ASSERT_EQ(SafeTimeOf(tracker_.Compute(registry), stream1_), std::nullopt);

  ASSERT_EQ(tracker_.ProcessReport("ts3", 1, MakeReport(1, true, {{stream1_, 70, {"t3"}}})), 1);
  ASSERT_EQ(SafeTimeOf(tracker_.Compute(registry), stream1_), HybridTime(50));
}

TEST_F(CdcTableSafeTimeTrackerTest, SysCatalogTabletIsRequiredWhenPolled) {
  cdc::CdcTablePollerRegistryPB registry;
  auto* stream = AddStream(&registry, stream1_, {"t1"}, true /* poll_sys_catalog */);
  ASSERT_EQ(tracker_.ProcessReport("ts1", 1, MakeReport(1, true, {{stream1_, 100, {"t1"}}})), 1);
  ASSERT_EQ(SafeTimeOf(tracker_.Compute(registry), stream1_), std::nullopt);

  stream->set_poll_sys_catalog(false);
  ASSERT_EQ(SafeTimeOf(tracker_.Compute(registry), stream1_), HybridTime(100));
}

// A tablet that two tservers report, as the old and the new leader do for a while, counts with
// the higher of the two safe times: each is a lower bound for it. A tserver that stops, and still
// counts as alive, holds back no tablet that has a new leader.
TEST_F(CdcTableSafeTimeTrackerTest, TabletReportedTwice) {
  cdc::CdcTablePollerRegistryPB registry;
  AddStream(&registry, stream1_, {"t1", "t2"}, false /* poll_sys_catalog */);
  ASSERT_EQ(
      tracker_.ProcessReport("ts1", 1, MakeReport(1, true, {{stream1_, 40, {"t1", "t2"}}})), 1);
  ASSERT_EQ(tracker_.ProcessReport("ts2", 1, MakeReport(1, true, {{stream1_, 100, {"t1"}}})), 1);
  ASSERT_EQ(SafeTimeOf(tracker_.Compute(registry), stream1_), HybridTime(40));
  ASSERT_EQ(tracker_.ProcessReport("ts3", 1, MakeReport(1, true, {{stream1_, 90, {"t2"}}})), 1);
  ASSERT_EQ(SafeTimeOf(tracker_.Compute(registry), stream1_), HybridTime(90));
}

// The highest CDC safe time each database was handed out with, by any tserver, also one whose
// tablets the tracker does not have.
TEST_F(CdcTableSafeTimeTrackerTest, MaxHandedOutSafeTimes) {
  auto report1 = MakeReport(1, true, {{stream1_, 100, {"t1"}}});
  (*report1.mutable_namespace_safe_times())["ns1"] = 80;
  (*report1.mutable_namespace_safe_times())["ns2"] = 30;
  auto report2 = MakeReport(4, false, {{stream1_, 100, {}}});
  (*report2.mutable_namespace_safe_times())["ns1"] = 90;
  ASSERT_EQ(tracker_.ProcessReport("ts1", 1, report1), 1);
  ASSERT_EQ(tracker_.ProcessReport("ts2", 1, report2), std::nullopt);
  const auto handed_out = tracker_.MaxHandedOutSafeTimes();
  ASSERT_EQ(handed_out.size(), 2);
  ASSERT_EQ(handed_out.at("ns1"), HybridTime(90));
  ASSERT_EQ(handed_out.at("ns2"), HybridTime(30));
  ASSERT_TRUE(tracker_.HasReportOf("ts2"));
  ASSERT_FALSE(tracker_.HasReportOf("ts3"));
}

// Once the tablets of a cover_seqno are acked, the tserver sends only the safe times.
TEST_F(CdcTableSafeTimeTrackerTest, SafeTimesWithoutTablets) {
  cdc::CdcTablePollerRegistryPB registry;
  AddStream(&registry, stream1_, {"t1"}, false /* poll_sys_catalog */);
  ASSERT_EQ(tracker_.ProcessReport("ts1", 1, MakeReport(3, true, {{stream1_, 100, {"t1"}}})), 3);
  ASSERT_EQ(tracker_.ProcessReport("ts1", 1, MakeReport(3, false, {{stream1_, 200, {}}})), 3);
  ASSERT_EQ(SafeTimeOf(tracker_.Compute(registry), stream1_), HybridTime(200));
}

// Safe times of a cover_seqno whose tablets the tracker does not have, after a master leader
// change for one, hold back every stream until the tablets come: they can be those of any stream.
TEST_F(CdcTableSafeTimeTrackerTest, UnknownCoverSeqnoHoldsEveryStream) {
  cdc::CdcTablePollerRegistryPB registry;
  AddStream(&registry, stream1_, {"t1"}, false /* poll_sys_catalog */);
  AddStream(&registry, stream2_, {"t2"}, false /* poll_sys_catalog */);
  ASSERT_EQ(tracker_.ProcessReport("ts1", 1, MakeReport(1, true, {{stream1_, 100, {"t1"}}})), 1);
  ASSERT_EQ(tracker_.ProcessReport("ts2", 1, MakeReport(1, true, {{stream2_, 100, {"t2"}}})), 1);
  ASSERT_EQ(tracker_.Compute(registry).size(), 2);

  // ts2 moved on to cover_seqno 2 with a master that this one does not know of.
  ASSERT_EQ(
      tracker_.ProcessReport("ts2", 1, MakeReport(2, false, {{stream2_, 300, {}}})), std::nullopt);
  ASSERT_TRUE(tracker_.Compute(registry).empty());

  ASSERT_EQ(
      tracker_.ProcessReport(
          "ts2", 1, MakeReport(2, true, {{stream1_, 50, {"t1"}}, {stream2_, 300, {"t2"}}})),
      2);
  const auto safe_times = tracker_.Compute(registry);
  ASSERT_EQ(SafeTimeOf(safe_times, stream1_), HybridTime(100));
  ASSERT_EQ(SafeTimeOf(safe_times, stream2_), HybridTime(300));
}

// A restarted tserver starts its cover_seqno over. Its first report replaces the ones from before
// the restart, also when the cover_seqno is the same.
TEST_F(CdcTableSafeTimeTrackerTest, TserverRestart) {
  cdc::CdcTablePollerRegistryPB registry;
  AddStream(&registry, stream1_, {"t1", "t2"}, false /* poll_sys_catalog */);
  ASSERT_EQ(
      tracker_.ProcessReport("ts1", 1, MakeReport(1, true, {{stream1_, 100, {"t1", "t2"}}})), 1);
  ASSERT_EQ(
      tracker_.ProcessReport("ts1", 2, MakeReport(1, false, {{stream1_, 200, {}}})), std::nullopt);
  ASSERT_TRUE(tracker_.Compute(registry).empty());

  // After the restart the tserver only leads t1.
  ASSERT_EQ(tracker_.ProcessReport("ts1", 2, MakeReport(1, true, {{stream1_, 200, {"t1"}}})), 1);
  ASSERT_EQ(SafeTimeOf(tracker_.Compute(registry), stream1_), std::nullopt);
}

// A tserver that reports no tablets any more no longer covers the ones it reported before.
TEST_F(CdcTableSafeTimeTrackerTest, TserverWithoutTablets) {
  cdc::CdcTablePollerRegistryPB registry;
  AddStream(&registry, stream1_, {"t1"}, false /* poll_sys_catalog */);
  ASSERT_EQ(tracker_.ProcessReport("ts1", 1, MakeReport(1, true, {{stream1_, 10, {"t1"}}})), 1);
  ASSERT_EQ(SafeTimeOf(tracker_.Compute(registry), stream1_), HybridTime(10));

  ASSERT_EQ(tracker_.ProcessReport("ts1", 1, MakeReport(2, true, {})), 2);
  ASSERT_EQ(SafeTimeOf(tracker_.Compute(registry), stream1_), std::nullopt);
  ASSERT_EQ(tracker_.ProcessReport("ts2", 1, MakeReport(1, true, {{stream1_, 100, {"t1"}}})), 1);
  ASSERT_EQ(SafeTimeOf(tracker_.Compute(registry), stream1_), HybridTime(100));
}

// The report of a tserver that is gone covers its tablets until it is removed. Then they have to be
// covered by their new leaders.
TEST_F(CdcTableSafeTimeTrackerTest, RemoveTservers) {
  cdc::CdcTablePollerRegistryPB registry;
  AddStream(&registry, stream1_, {"t1", "t2"}, false /* poll_sys_catalog */);
  ASSERT_EQ(tracker_.ProcessReport("ts1", 1, MakeReport(1, true, {{stream1_, 10, {"t1"}}})), 1);
  ASSERT_EQ(tracker_.ProcessReport("ts2", 1, MakeReport(1, true, {{stream1_, 100, {"t2"}}})), 1);
  ASSERT_EQ(SafeTimeOf(tracker_.Compute(registry), stream1_), HybridTime(10));

  tracker_.RemoveTservers([](const std::string& ts_uuid) { return ts_uuid != "ts1"; });
  ASSERT_EQ(SafeTimeOf(tracker_.Compute(registry), stream1_), std::nullopt);

  ASSERT_EQ(
      tracker_.ProcessReport("ts2", 1, MakeReport(2, true, {{stream1_, 90, {"t1", "t2"}}})), 2);
  ASSERT_EQ(SafeTimeOf(tracker_.Compute(registry), stream1_), HybridTime(90));
}

// A tablet that the registry gets after the reports were taken is not covered by them.
TEST_F(CdcTableSafeTimeTrackerTest, TabletAddedToRegistry) {
  cdc::CdcTablePollerRegistryPB registry;
  auto* stream = AddStream(&registry, stream1_, {"t1"}, false /* poll_sys_catalog */);
  ASSERT_EQ(tracker_.ProcessReport("ts1", 1, MakeReport(1, true, {{stream1_, 100, {"t1"}}})), 1);
  ASSERT_EQ(SafeTimeOf(tracker_.Compute(registry), stream1_), HybridTime(100));

  stream->add_tablet_ids("t2");
  ASSERT_EQ(SafeTimeOf(tracker_.Compute(registry), stream1_), std::nullopt);
}

// Reported tablets that the registry no longer has, and streams it does not have, are ignored.
TEST_F(CdcTableSafeTimeTrackerTest, TabletsNotInRegistry) {
  cdc::CdcTablePollerRegistryPB registry;
  AddStream(&registry, stream1_, {"t1"}, false /* poll_sys_catalog */);
  ASSERT_EQ(
      tracker_.ProcessReport(
          "ts1", 1,
          MakeReport(1, true, {{stream1_, 100, {"t1", "old"}}, {stream2_, 5, {"t2"}}})),
      1);
  const auto safe_times = tracker_.Compute(registry);
  ASSERT_EQ(safe_times.size(), 1);
  ASSERT_EQ(SafeTimeOf(safe_times, stream1_), HybridTime(100));
}

// The highest safe time that a tserver reports for a stream, whether or not every tablet of the
// stream is covered. A report whose tablets are not known says nothing of how far a tablet is.
TEST_F(CdcTableSafeTimeTrackerTest, MaxReportedSafeTimes) {
  ASSERT_TRUE(tracker_.MaxReportedSafeTimes().empty());

  ASSERT_EQ(tracker_.ProcessReport("ts1", 1, MakeReport(1, true, {{stream1_, 100, {"t1"}}})), 1);
  ASSERT_EQ(
      tracker_.ProcessReport(
          "ts2", 1, MakeReport(1, true, {{stream1_, 50, {"t2"}}, {stream2_, 30, {"t4"}}})),
      1);
  auto max_safe_times = tracker_.MaxReportedSafeTimes();
  ASSERT_EQ(SafeTimeOf(max_safe_times, stream1_), HybridTime(100));
  ASSERT_EQ(SafeTimeOf(max_safe_times, stream2_), HybridTime(30));

  ASSERT_EQ(
      tracker_.ProcessReport("ts3", 1, MakeReport(7, false, {{stream2_, 200, {}}})),
      std::nullopt);
  max_safe_times = tracker_.MaxReportedSafeTimes();
  ASSERT_EQ(SafeTimeOf(max_safe_times, stream1_), HybridTime(100));
  ASSERT_EQ(SafeTimeOf(max_safe_times, stream2_), HybridTime(30));
}

}  // namespace yb::master
