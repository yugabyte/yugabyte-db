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


#include <map>
#include <set>
#include <string>
#include <vector>

#include <gtest/gtest.h>

#include "yb/master/cdc_table_sys_catalog_pollers.h"

#include "yb/util/flags.h"
#include "yb/util/test_util.h"

DECLARE_int32(cdc_table_sys_catalog_poller_heartbeat_timeout_ms);
DECLARE_int32(cdc_table_sys_catalog_poller_request_timeout_ms);

using namespace std::literals;

namespace yb::master {

class CdcTableSysCatalogPollersTest : public YBTest {
 protected:
  using Candidate = CdcTableSysCatalogPollers::Candidate;

  void SetUp() override {
    YBTest::SetUp();
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_cdc_table_sys_catalog_poller_heartbeat_timeout_ms) = 4000;
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_cdc_table_sys_catalog_poller_request_timeout_ms) = 100000;
  }

  std::string Choose() { return pollers_.Choose(stream_, tservers_, now_); }

  void SetTimeSinceHeartbeat(const std::string& ts_uuid, MonoDelta time) {
    Find(ts_uuid).time_since_heartbeat = time;
  }

  Candidate& Find(const std::string& ts_uuid) {
    for (auto& tserver : tservers_) {
      if (tserver.ts_uuid == ts_uuid) {
        return tserver;
      }
    }
    LOG(FATAL) << "No tserver " << ts_uuid;
  }

  void Remove(const std::string& ts_uuid) {
    std::erase_if(tservers_, [&](const auto& tserver) { return tserver.ts_uuid == ts_uuid; });
  }

  static std::vector<Candidate> Tservers(int count) {
    std::vector<Candidate> result;
    for (int i = 1; i <= count; ++i) {
      result.push_back(Candidate{
          .ts_uuid = "ts" + std::to_string(i), .time_since_heartbeat = 0ms, .is_eligible = true});
    }
    return result;
  }

  const xrepl::StreamId stream_ = xrepl::StreamId::GenerateRandom();
  std::vector<Candidate> tservers_ = Tservers(3);
  MonoTime now_ = MonoTime::Now();
  CdcTableSysCatalogPollers pollers_;
};

// Many streams are spread over the tservers. When one goes, only its streams move.
TEST_F(CdcTableSysCatalogPollersTest, StreamsAreSpread) {
  std::map<xrepl::StreamId, std::string> chosen;
  std::map<std::string, int> count;
  for (int i = 0; i < 300; ++i) {
    const auto stream_id = xrepl::StreamId::GenerateRandom();
    chosen[stream_id] = pollers_.Choose(stream_id, tservers_, now_);
    ++count[chosen[stream_id]];
  }
  ASSERT_EQ(count.size(), 3);
  for (const auto& [ts_uuid, streams] : count) {
    ASSERT_GT(streams, 50) << ts_uuid;
  }

  Remove("ts1");
  for (const auto& [stream_id, before] : chosen) {
    const auto after = pollers_.Choose(stream_id, tservers_, now_);
    if (before == "ts1") {
      ASSERT_NE(after, "ts1");
    } else {
      ASSERT_EQ(after, before);
    }
  }
}

// The current tserver has twice the time to heartbeat that another one has, and does not get the
// poller back once it has lost it.
TEST_F(CdcTableSysCatalogPollersTest, MovesOffTserverWithoutHeartbeats) {
  const auto first = Choose();
  SetTimeSinceHeartbeat(first, 3900ms);
  ASSERT_EQ(Choose(), first);
  SetTimeSinceHeartbeat(first, 4000ms);
  const auto second = Choose();
  ASSERT_NE(second, first);
  SetTimeSinceHeartbeat(first, 0ms);
  ASSERT_EQ(Choose(), second);

  // The third one is not fresh enough to take over.
  for (const auto& tserver : Tservers(3)) {
    if (tserver.ts_uuid != first && tserver.ts_uuid != second) {
      SetTimeSinceHeartbeat(tserver.ts_uuid, 2100ms);
    }
  }
  SetTimeSinceHeartbeat(second, 4000ms);
  ASSERT_EQ(Choose(), first);
}

TEST_F(CdcTableSysCatalogPollersTest, MovesOffIneligibleTserver) {
  const auto first = Choose();
  Find(first).is_eligible = false;
  const auto second = Choose();
  ASSERT_NE(second, first);

  // With no eligible tserver, any will do, and the poller stays.
  for (auto& tserver : tservers_) {
    tserver.is_eligible = false;
  }
  ASSERT_EQ(Choose(), second);
}

// Without a live tserver, the choice stays what it was.
TEST_F(CdcTableSysCatalogPollersTest, NoCandidates) {
  ASSERT_EQ(pollers_.Choose(stream_, {}, now_), "");
  const auto first = Choose();
  ASSERT_EQ(pollers_.Choose(stream_, {}, now_), first);
}

// A tserver that heartbeats and does not poll loses the poller. Its requests keep the poller where
// it is, and those of another tserver do not.
TEST_F(CdcTableSysCatalogPollersTest, MovesWhenRequestsStop) {
  const auto first = Choose();
  for (int i = 0; i < 5; ++i) {
    now_ += 99s;
    pollers_.RequestReceived(stream_, first, now_);
    ASSERT_EQ(Choose(), first);
  }
  now_ += 99s;
  pollers_.RequestReceived(stream_, first == "ts1" ? "ts2" : "ts1", now_);
  ASSERT_EQ(Choose(), first);
  now_ += 1s;
  ASSERT_NE(Choose(), first);
}

// The tservers get their turn one after the other, and the time that each gets doubles, up to 16
// times. A tserver that polls for long enough ends that.
TEST_F(CdcTableSysCatalogPollersTest, BacksOffWhileNoTserverPolls) {
  std::vector<std::string> chosen{Choose()};
  for (const auto timeout : {100s, 200s, 400s, 800s, 1600s, 1600s}) {
    now_ += timeout - 1s;
    ASSERT_EQ(Choose(), chosen.back());
    now_ += 1s;
    chosen.push_back(Choose());
    ASSERT_NE(chosen.back(), chosen[chosen.size() - 2]);
  }
  ASSERT_EQ(std::set<std::string>(chosen.begin(), chosen.begin() + 3).size(), 3);

  for (int i = 0; i < 17; ++i) {
    now_ += 99s;
    pollers_.RequestReceived(stream_, chosen.back(), now_);
  }
  now_ += 99s;
  ASSERT_EQ(Choose(), chosen.back());
  now_ += 1s;
  ASSERT_NE(Choose(), chosen.back());
}

TEST_F(CdcTableSysCatalogPollersTest, OnlyTserverKeepsThePoller) {
  tservers_ = Tservers(1);
  ASSERT_EQ(Choose(), "ts1");
  now_ += 1000s;
  ASSERT_EQ(Choose(), "ts1");
}

}  // namespace yb::master
