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

// The helpers of the tests of the CDC safe time and of the layers above it: the safe time a
// walsender gets from a tserver, sampled against the rows of the CDC table.

#pragma once

#include <functional>

#include "yb/integration-tests/cdcsdk_cdc_table_test_base.h"

#include "yb/master/xcluster/xcluster_manager.h"

#include "yb/tserver/pg_client.proxy.h"

namespace yb::cdc {

class CDCSDKCdcTableSafeTimeTest : public CDCSDKCdcTableTest {
 public:
  // A hybrid time that no change committed so far is later than.
  // The servers share the wall clock of the test process. A clock of one of them cannot be used:
  // tests stop any of them while other threads take the time.
  HybridTime Now() { return HybridTime::FromMicros(GetCurrentTimeMicros()); }

  // The CDC safe time of the database that a walsender on the given tserver gets. Invalid if the
  // database has none.
  Result<HybridTime> CdcSafeTime(size_t tserver_index, PgOid database_oid) {
    return CdcSafeTime(TserverAddress(tserver_index), database_oid);
  }

  HostPort TserverAddress(size_t tserver_index) {
    return HostPort::FromBoundEndpoint(
        test_cluster()->mini_tablet_server(tserver_index)->bound_rpc_addr());
  }

  Result<HybridTime> CdcSafeTime(
      const HostPort& tserver, PgOid database_oid, MonoDelta timeout = kTimeout) {
    tserver::PgClientServiceProxy proxy(&test_client()->proxy_cache(), tserver);
    tserver::PgGetCdcSafeTimeRequestPB req;
    req.set_db_oid(database_oid);
    tserver::PgGetCdcSafeTimeResponsePB resp;
    rpc::RpcController controller;
    controller.set_timeout(timeout);
    RETURN_NOT_OK(proxy.GetCdcSafeTime(req, &resp, &controller));
    if (resp.has_status()) {
      RETURN_NOT_OK(StatusFromPB(resp.status()));
    }
    return resp.safe_time() ? HybridTime(resp.safe_time()) : HybridTime::kInvalid;
  }

  // The CDC safe time of the database that the master leader has persisted. Invalid if it has
  // none.
  Result<HybridTime> MasterCdcSafeTime(PgOid database_oid) {
    const auto safe_times = VERIFY_RESULT(LeaderCatalogManager())
                                ->GetXClusterManagerImpl()
                                ->GetCdcNamespaceToSafeTimeMap();
    const auto it = safe_times.find(GetPgsqlNamespaceId(database_oid));
    return it == safe_times.end() ? HybridTime::kInvalid : it->second;
  }

  // The indexes of the tservers that run a poller of the sys catalog tablet.
  std::vector<size_t> SysCatalogPollers() {
    std::vector<size_t> result;
    for (size_t i = 0; i < test_cluster()->num_tablet_servers(); ++i) {
      auto* mini_tserver = test_cluster()->mini_tablet_server(i);
      if (!mini_tserver->is_started()) {
        continue;
      }
      auto* consumer = mini_tserver->server()->GetXClusterConsumer();
      if (!consumer) {
        continue;
      }
      for (const auto& poller : consumer->TEST_ListPollers()) {
        if (poller->GetProducerTabletInfo().tablet_id == master::kSysCatalogTabletId) {
          result.push_back(i);
          break;
        }
      }
    }
    return result;
  }

  // Waits for the CDC safe time on the tserver to reach min_safe_time, and returns it.
  Result<HybridTime> WaitForCdcSafeTime(
      size_t tserver_index, PgOid database_oid, HybridTime min_safe_time) {
    HybridTime safe_time;
    RETURN_NOT_OK(LoggedWaitFor(
        [&]() -> Result<bool> {
          safe_time = VERIFY_RESULT(CdcSafeTime(tserver_index, database_oid));
          return safe_time.is_valid() && safe_time >= min_safe_time;
        },
        kTimeout,
        Format("Wait for the CDC safe time on tserver $0 to reach $1", tserver_index,
               min_safe_time)));
    return safe_time;
  }

  Status WaitForCdcSafeTimeOnAllTservers(PgOid database_oid) {
    for (size_t i = 0; i < test_cluster()->num_tablet_servers(); ++i) {
      RETURN_NOT_OK(WaitForCdcSafeTime(i, database_oid, HybridTime::kMin));
    }
    return Status::OK();
  }

  // Keeps getting the CDC safe time from every tserver for the given time. Each must have one,
  // and is passed to check.
  void CheckCdcSafeTimeFor(
      MonoDelta duration, PgOid database_oid,
      const std::function<void(size_t tserver_index, HybridTime safe_time)>& check) {
    const auto deadline = CoarseMonoClock::Now() + duration;
    while (CoarseMonoClock::Now() < deadline) {
      for (size_t i = 0; i < test_cluster()->num_tablet_servers(); ++i) {
        const auto safe_time = ASSERT_RESULT(CdcSafeTime(i, database_oid));
        ASSERT_TRUE(safe_time.is_valid()) << "On tserver " << i;
        ASSERT_NO_FATALS(check(i, safe_time));
      }
      SleepFor(200ms);
    }
  }

  Result<int64_t> CountChangesUpTo(pgwrapper::PGConn& conn, HybridTime commit_time) {
    return CountChanges(conn, Format("commit_time <= $0", commit_time.ToUint64()));
  }

  // The number of changes up to a CDC safe time must not grow once a reader could have got that
  // safe time: a change that shows up later is one that the reader has missed. This keeps
  // getting the safe time from every tserver until stopped, and records the number of changes up
  // to it.
  //
  // With servers_restart, a tserver may be down, or may not have heard from the master since it
  // started and so have no safe time, and a query may fail while leaders move. A reader waits in
  // each of these cases, so they are skipped. What a tserver does hand out is held to the same.
  void StartSafeTimeSampling(
      TestThreadHolder* thread_holder, PgOid database_oid,
      std::map<HybridTime, int64_t>* changes_up_to, bool servers_restart = false) {
    // Not asked of a tserver while it may be down.
    std::vector<HostPort> tservers;
    for (size_t i = 0; i < test_cluster()->num_tablet_servers(); ++i) {
      tservers.push_back(TserverAddress(i));
    }
    thread_holder->AddThreadFunctor(
        [this, database_oid, changes_up_to, servers_restart, tservers,
         &stop = thread_holder->stop_flag()] {
          auto conn = ASSERT_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
          std::vector<HybridTime> last_safe_time(tservers.size(), HybridTime::kMin);
          while (!stop.load(std::memory_order_acquire)) {
            for (size_t i = 0; i < last_safe_time.size(); ++i) {
              auto safe_time_result = CdcSafeTime(
                  tservers[i], database_oid, servers_restart ? 5s * kTimeMultiplier : kTimeout);
              if (servers_restart && (!safe_time_result.ok() || !safe_time_result->is_valid())) {
                continue;
              }
              const auto safe_time = ASSERT_RESULT(std::move(safe_time_result));
              ASSERT_TRUE(safe_time.is_valid());
              ASSERT_GE(safe_time, last_safe_time[i]) << "On tserver " << i;
              last_safe_time[i] = safe_time;
              auto changes_result = CountChangesUpTo(conn, safe_time);
              if (servers_restart && !changes_result.ok()) {
                continue;
              }
              const auto changes = ASSERT_RESULT(std::move(changes_result));
              auto [it, inserted] = changes_up_to->emplace(safe_time, changes);
              ASSERT_EQ(it->second, changes)
                  << "Changes up to safe time " << safe_time << " arrived late";
            }
            SleepFor(200ms);
          }
        });
  }

  // To be called once the threads above have stopped. Every row of the table has to be in the CDC
  // table, by the time the CDC safe time covers it, and no change may have arrived after a safe
  // time that covered it had been handed out.
  void VerifyInsertsAndSampledSafeTimes(
      pgwrapper::PGConn& conn, PgOid database_oid, const std::string& table_name,
      const std::map<HybridTime, int64_t>& changes_up_to) {
    const auto num_rows =
        ASSERT_RESULT(conn.FetchRow<int64_t>(Format("SELECT count(*) FROM $0", table_name)));
    ASSERT_GT(num_rows, 0);

    // Once the safe time is past the last commit the changes are there, with no wait for them.
    const auto safe_time = ASSERT_RESULT(WaitForCdcSafeTime(0, database_oid, Now()));
    ASSERT_EQ(ASSERT_RESULT(CountChangesUpTo(conn, safe_time)), num_rows);
    ASSERT_NO_FATALS(VerifyInserts(conn, table_name));
    ASSERT_NO_FATALS(VerifySampledSafeTimes(conn, changes_up_to));
  }

  // To be called once the sampling thread has stopped.
  void VerifySampledSafeTimes(
      pgwrapper::PGConn& conn, const std::map<HybridTime, int64_t>& changes_up_to) {
    ASSERT_FALSE(changes_up_to.empty());
    for (const auto& [sampled_safe_time, changes] : changes_up_to) {
      ASSERT_EQ(ASSERT_RESULT(CountChangesUpTo(conn, sampled_safe_time)), changes)
          << "Changes up to safe time " << sampled_safe_time << " arrived late";
    }
  }

  // Runs a scenario of the layer below with the CDC safe time sampled throughout: a paused poller
  // holds it back, and no change shows up below a safe time that was handed out.
  CdcTableScenarioHooks SafeTimeHooks(std::map<HybridTime, int64_t>* changes_up_to) {
    return {
        .start =
            [this, changes_up_to](pgwrapper::PGConn& conn, TestThreadHolder* thread_holder) {
              const auto database_oid = ASSERT_RESULT(DatabaseOid(conn));
              ASSERT_OK(WaitForCdcSafeTimeOnAllTservers(database_oid));
              StartSafeTimeSampling(thread_holder, database_oid, changes_up_to);
            },
        .poller_paused =
            [this](pgwrapper::PGConn& conn, MicrosTime unread_changes_written) {
              const auto database_oid = ASSERT_RESULT(DatabaseOid(conn));
              ASSERT_LT(
                  ASSERT_RESULT(CdcSafeTime(0, database_oid)),
                  HybridTime::FromMicros(unread_changes_written));
            },
        .verify =
            [this, changes_up_to](pgwrapper::PGConn& conn) {
              const auto database_oid = ASSERT_RESULT(DatabaseOid(conn));
              VerifyInsertsAndSampledSafeTimes(conn, database_oid, "t1", *changes_up_to);
            }};
  }

  // Drops the slot once nothing has used it within ysql_cdc_active_replication_slot_window_ms.
  Status DropInactiveSlot(pgwrapper::PGConn& conn, const std::string& slot_name) {
    return LoggedWaitFor(
        [&]() -> Result<bool> {
          auto status = conn.FetchFormat("SELECT pg_drop_replication_slot('$0')", slot_name);
          if (!status.ok() && status.status().ToString().find("is active") != std::string::npos) {
            return false;
          }
          RETURN_NOT_OK(status);
          return true;
        },
        kTimeout, Format("Drop slot $0", slot_name));
  }
};

}  // namespace yb::cdc
