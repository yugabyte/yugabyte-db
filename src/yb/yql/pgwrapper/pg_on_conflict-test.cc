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

#include "yb/common/common.pb.h"

#include "yb/util/random_util.h"
#include "yb/util/scope_exit.h"
#include "yb/util/test_thread_holder.h"
#include "yb/util/tsan_util.h"

#include "yb/yql/pgwrapper/libpq_test_base.h"
#include "yb/yql/pgwrapper/libpq_utils.h"

using namespace std::literals;

DECLARE_int64(external_mini_cluster_max_log_bytes);

namespace yb {
namespace pgwrapper {

class PgOnConflictTest : public LibPqTestBase {
 protected:
  void TestOnConflict(bool kill_master, const MonoDelta& duration);

  void UpdateMiniClusterOptions(ExternalMiniClusterOptions* opts) override {
    // Disable tracing for this test to avoid generating too much logging output.
    opts->extra_tserver_flags.push_back("--enable_tracing=false");
    opts->extra_master_flags.push_back("--enable_tracing=false");
  }
};

class PgFailOnConflictTest : public PgOnConflictTest {
 protected:
  void UpdateMiniClusterOptions(ExternalMiniClusterOptions* opts) override {
    PgOnConflictTest::UpdateMiniClusterOptions(opts);
    // This test depends on fail-on-conflict concurrency control to perform its validation.
    // TODO(wait-queues): https://github.com/yugabyte/yugabyte-db/issues/17871
    opts->extra_tserver_flags.push_back("--enable_wait_queues=false");
    opts->extra_tserver_flags.push_back("--yb_enable_read_committed_isolation=true");
    // Disable the tserver's lease expiry check as the window between killing and resuming a master
    // can exceed the lease TTL.
    opts->extra_tserver_flags.push_back("--TEST_enable_ysql_operation_lease_expiry_check=false");
  }
};

namespace {

struct OnConflictKey {
  int key;
  size_t operation_index = 0;
};

constexpr int kMaxBatchSize = 5;

struct BatchInfo {
  int key;
  char append_char; // Zero means read request
  std::string read_value;

  std::string ToString() const {
    if (append_char) {
      char x[2] = {append_char, 0};
      return Format("[$0+$1]", key, x);
    } else {
      return Format("[$0 $1]", key, read_value);
    }
  }

  bool ComesBefore(const BatchInfo& rhs) const {
    if (key != rhs.key) {
      return false;
    }
    if (append_char) {
      if (rhs.append_char) {
        return false;
      }
      // rhs see our append
      return rhs.read_value.find(append_char) != std::string::npos;
    } else if (!rhs.append_char) {
      // rhs has larger list
      return read_value.length() < rhs.read_value.length();
    } else {
      // we don't see the result of rhs
      return read_value.find(rhs.append_char) == std::string::npos;
    }
  }
};

struct TransactionInfo {
  typedef std::array<BatchInfo, kMaxBatchSize> Batches;
  typedef Batches::const_iterator const_iterator;

  int batch_size = 0;
  Batches batches;
  int last_visit = 0; // Used to check whether this vertex was visited by current DFS run.

  const_iterator begin() const {
    return batches.begin();
  }

  const_iterator end() const {
    return batches.begin() + batch_size;
  }

  bool ComesBefore(const TransactionInfo& rhs) const {
    for (const auto& lbatch : *this) {
      for (const auto& rbatch : rhs) {
        if (lbatch.ComesBefore(rbatch)) {
          return true;
        }
      }
    }
    return false;
  }
};

class OnConflictHelper {
 public:
  explicit OnConflictHelper(size_t concurrent_keys)
      : concurrent_keys_(concurrent_keys), active_keys_(concurrent_keys) {
    for(size_t i = 0; i != concurrent_keys; ++i) {
      active_keys_[i].key = ++next_key_;
    }
    for (auto i = 'A'; i <= 'Z'; ++i) {
      chars_.push_back(i);
    }
  }

  std::pair<int, char> RandomPair() {
    size_t i = RandomUniformInt<size_t>(0, concurrent_keys_ - 1);
    std::lock_guard lock(mutex_);
    auto& key = active_keys_[i];
    char append_char;
    if (RandomUniformBool()) {
      append_char = 0; // Read key
    } else {
      append_char = chars_[key.operation_index];
      if (++key.operation_index == chars_.size()) {
        key.key = ++next_key_;
        key.operation_index = 0;
      }
    }
    return std::make_pair(key.key, append_char);
  }

  void Committed(TransactionInfo&& info) {
    std::lock_guard lock(mutex_);
    committed_.push_back(std::move(info));
  }

  void Report() {
    LOG(INFO) << "Committed transactions:";

    ordered_.reserve(committed_.size());
    // Iteration order does not matter here, so we iterate from end to have lower keys at the start
    // of the list.
    for (auto it = committed_.rbegin(); it != committed_.rend(); ++it) {
      if (it->last_visit == 0) {
        DepthFirstSearch(&*it, nullptr /* dest */);
      }
    }

    std::reverse(ordered_.begin(), ordered_.end());

    for (const auto* info : ordered_) {
      LOG(INFO) << "  " << yb::ToString(*info);
    }

    int inversions = 0;
    for (auto it = ordered_.begin(); it != ordered_.end(); ++it) {
      for (auto j = ordered_.begin(); j != it; ++j) {
        if ((**it).ComesBefore(**j)) {
          LOG(INFO) << "Order inversion: " << yb::ToString(**it) << " and " << yb::ToString(**j);
          ++inversions;
          ++query_;
          DepthFirstSearch(*j, *it);
        }
      }
    }

    ASSERT_EQ(inversions, 0);
  }

 private:
  // Returns true if dest was reached.
  bool DepthFirstSearch(TransactionInfo* v, TransactionInfo* dest) {
    v->last_visit = query_;
    if (v == dest) {
      LOG(INFO) << "  " << yb::ToString(*v);
      return true;
    }
    for (auto& target : committed_) {
      if (target.last_visit < query_ && v->ComesBefore(target)) {
        if (DepthFirstSearch(&target, dest)) {
          LOG(INFO) << "  " << yb::ToString(*v);
          return true;
        }
      }
    }
    if (!dest) {
      ordered_.push_back(v);
    }
    return false;
  }

  const size_t concurrent_keys_;
  std::string chars_;

  std::mutex mutex_;
  int next_key_ = 0;
  std::vector<OnConflictKey> active_keys_;
  std::vector<TransactionInfo> committed_;
  std::vector<TransactionInfo*> ordered_;
  // Number of depth-first search run, used to filter visited vertexes.
  int query_ = 1;
};

}  // anonymous namespace

// Check that INSERT .. ON CONFLICT .. does not generate duplicate key errors.
void PgOnConflictTest::TestOnConflict(bool kill_master, const MonoDelta& duration) {
#ifndef NDEBUG
  constexpr int kWriters = RegularBuildVsSanitizers(15, 5);
#else
  constexpr int kWriters = 25;
#endif
  auto conn = ASSERT_RESULT(Connect());

  ASSERT_OK(conn.Execute("CREATE TABLE test (k int PRIMARY KEY, v TEXT)"));

  std::atomic<int> processed(0);
  TestThreadHolder thread_holder;
  OnConflictHelper helper(3);
  for (int i = 0; i != kWriters; ++i) {
    thread_holder.AddThreadFunctor(
        [this, &stop = thread_holder.stop_flag(), &processed, &helper] {
      SetFlagOnExit set_flag_on_exit(&stop);
      auto connection = ASSERT_RESULT(Connect());
      char value[2] = "0";
      while (!stop.load(std::memory_order_acquire)) {
        int batch_size = RandomUniformInt(2, kMaxBatchSize);
        TransactionInfo transaction_info;
        transaction_info.batch_size = batch_size;
        bool ok = false;
        if (batch_size != 1) {
          ASSERT_OK(connection.Execute("START TRANSACTION ISOLATION LEVEL SERIALIZABLE"));
        }
        auto se = ScopeExit([&connection, batch_size, &ok, &processed, &helper, &transaction_info] {
          if (batch_size != 1) {
            if (ok) {
              auto status = connection.Execute("COMMIT");
              if (status.ok()) {
                ++processed;
                helper.Committed(std::move(transaction_info));
                return;
              }
              auto msg = status.message().ToBuffer();
              if (msg.find("expired or aborted by a conflict") == std::string::npos &&
                  msg.find("Transaction aborted") == std::string::npos) {
                ASSERT_OK(status);
              }
            }
            ASSERT_OK(connection.Execute("ROLLBACK"));
          } else if (ok) {
            // To re-enable this we need to decrease the lower bound of batch_size to 1.
            ++processed;
          }
        });
        ok = true;
        for (int j = 0; j != batch_size; ++j) {
          auto key_and_appended_char = helper.RandomPair();
          Status status;
          auto& current_batch = transaction_info.batches[j];
          current_batch.key = key_and_appended_char.first;
          current_batch.append_char = key_and_appended_char.second;
          if (key_and_appended_char.second) {
            value[0] = key_and_appended_char.second;
            status = connection.ExecuteFormat(
                "INSERT INTO test (k, v) VALUES ($0, '$1') ON CONFLICT (K) DO "
                "UPDATE SET v = CONCAT(test.v, '$1')",
                key_and_appended_char.first, value);
          } else {
            auto result = connection.FetchRows<std::string>(Format(
                "SELECT v FROM test WHERE k = $0", key_and_appended_char.first));
            if (!result.ok()) {
              status = result.status();
            } else if (!result->empty()) {
              ASSERT_EQ(result->size(), 1);
              current_batch.read_value = std::move(result->back());
            }
          }
          if (status.ok()) {
            continue;
          }
          ok = false;
          if (TransactionalFailure(status)) {
            break;
          }
          auto msg = status.message().ToBuffer();
          if (msg.find("Snapshot too old: Snapshot too old.") != std::string::npos ||
              msg.find("Attempted to commit expired transaction") != std::string::npos ||
              msg.find("Catalog Version Mismatch") != std::string::npos ||
              msg.find("Soft memory limit exceeded") != std::string::npos ||
              msg.find("timed out after deadline expired") != std::string::npos) {
            break;
          }

          ASSERT_OK(status);
        }
      }
    });
  }

  if (!kill_master) {
    thread_holder.WaitAndStop(duration.ToSteadyDuration());
  } else {
    // Every 15 seconds, pick a random master, then kill it if it is running, otherwise resume it.
    auto deadline = CoarseMonoClock::now() + duration;
    auto num_masters = cluster_->num_masters();
    while (!thread_holder.stop_flag().load(std::memory_order_acquire)) {
      MonoDelta left(deadline - CoarseMonoClock::now());
      if (left < MonoDelta::kZero) {
        break;
      }
      auto* master = cluster_->master(RandomUniformInt<size_t>(0, num_masters - 1));
      if (master->IsProcessAlive()) {
        std::this_thread::sleep_for(
            std::min(left, MonoDelta(20s) * kTimeMultiplier).ToSteadyDuration());
        LOG(INFO) << "Killing: " << master->uuid();
        master->Shutdown();
      } else {
        std::this_thread::sleep_for(
            std::min(left, MonoDelta(15s)).ToSteadyDuration());
        LOG(INFO) << "Resuming: " << master->uuid();
        ASSERT_OK(master->Start());
      }
      int live_masters = 0;
      for (size_t i = 0; i != num_masters; ++i) {
        if (cluster_->master(i)->IsProcessAlive()) {
          ++live_masters;
        }
      }
      LOG(INFO) << "Live masters: " << live_masters;
    }

    for (size_t i = 0; i != num_masters; ++i) {
      if (!cluster_->master(i)->IsProcessAlive()) {
        ASSERT_OK(cluster_->master(i)->Start());
      }
    }

    thread_holder.Stop();
  }

  for (;;) {
    auto rows_res = conn.FetchRows<int32_t, std::string>("SELECT * FROM test ORDER BY k");
    if (!rows_res.ok()) {
      ASSERT_TRUE(TransactionalFailure(rows_res.status())) << rows_res.status();
      continue;
    }
    for (const auto& [key, value] : *rows_res) {
      LOG(INFO) << "  " << key << ": " << value;
    }
    LOG(INFO) << "Total processed: " << processed.load(std::memory_order_acquire);
    break;
  }

  helper.Report();
}

TEST_F_EX(PgOnConflictTest, OnConflict, PgFailOnConflictTest) {
  TestOnConflict(false /* kill_master */, 120s);
}

TEST_F_EX(PgOnConflictTest, OnConflictWithKillMaster, PgFailOnConflictTest) {
  TestOnConflict(true /* kill_master */, 180s);
}

// When auto-commit fails block state switched to TBLOCK_ABORT.
// But correct state in this case is TBLOCK_DEFAULT.
// https://github.com/YugaByte/yugabyte-db/commit/73e966e5735efc21bf2ad43f9d961a488afbe050
TEST_F(PgOnConflictTest, NoTxnOnConflict) {
  constexpr int kWriters = 5;
  constexpr int kKeys = 20;
  auto conn = ASSERT_RESULT(Connect());

  ASSERT_OK(conn.Execute("CREATE TABLE test (k int PRIMARY KEY, v TEXT)"));

  TestThreadHolder thread_holder;
  for (int i = 0; i != kWriters; ++i) {
    thread_holder.AddThreadFunctor([this, &stop = thread_holder.stop_flag()] {
      SetFlagOnExit set_flag_on_exit(&stop);
      auto connection = ASSERT_RESULT(Connect());
      char value[2] = "0";
      while (!stop.load(std::memory_order_acquire)) {
        int key = RandomUniformInt(1, kKeys);
        value[0] = RandomUniformInt<uint8_t>('A', 'Z');
        auto status = connection.ExecuteFormat(
            "INSERT INTO test (k, v) VALUES ($0, '$1') ON CONFLICT (K) DO "
            "UPDATE SET v = CONCAT(test.v, '$1')",
            key, value);
        if (status.ok() || TransactionalFailure(status)) {
          continue;
        }
        ASSERT_OK(status);
      }
    });
  }

  thread_holder.WaitAndStop(30s);
  LOG(INFO) << yb::ToString(ASSERT_RESULT((conn.FetchRows<int32_t, std::string>(
      "SELECT * FROM test ORDER BY k"))));
}

TEST_F_EX(PgOnConflictTest, ValidSessionAfterTxnCommitConflict, PgFailOnConflictTest) {
  auto conn = ASSERT_RESULT(Connect());
  ASSERT_OK(conn.Execute("CREATE TABLE test (k int PRIMARY KEY)"));
  ASSERT_OK(conn.Execute("BEGIN TRANSACTION ISOLATION LEVEL REPEATABLE READ"));
  ASSERT_OK(conn.Execute("INSERT INTO test VALUES(1)"));
  auto extra_conn = ASSERT_RESULT(Connect());
  ASSERT_OK(extra_conn.Execute("INSERT INTO test VALUES(1)"));
  ASSERT_NOK(conn.Execute("COMMIT"));
  // Check connection is in valid state after failed COMMIT
  ASSERT_EQ(ASSERT_RESULT(conn.FetchRow<int32_t>("SELECT * FROM test")), 1);
}

// When a single statement Read Committed transaction executed outside of a begin block faces a
// kConflict, PG backend could sleep for a while delaying the next rpc which restarts the txn.
// PgClientSession early aborts such transactions before returning kConflict to the PG backend
// so as to progress other transactions waiting on a set of locks that could have been acquired
// by the former transaction. The below test asserts that such transactions are early aborted at
// PgClientSession.
//
// Note: The test is intended to be run with Fail-On-Conflict conflict management policy because
// we only sleep between query layer retries in Fail-on-Conflict mode.
TEST_F_EX(PgOnConflictTest, EarlyAbortSingleStatementReadCommittedTxn, PgFailOnConflictTest) {
  constexpr int kClients = 3;
  constexpr int kIters = 100;
  constexpr int kStatementTimeoutMs = 10000 * kTimeMultiplier;

  auto conn = ASSERT_RESULT(Connect());
  ASSERT_OK(conn.Execute("CREATE TABLE foo(k INT PRIMARY KEY, v INT)"));
  ASSERT_OK(conn.Execute("INSERT INTO foo SELECT generate_series(1, 10), 0"));

  ASSERT_OK(conn.StartTransaction(IsolationLevel::READ_COMMITTED));
  ASSERT_OK(conn.Fetch("SELECT * FROM foo WHERE k=1 FOR UPDATE"));

  TestThreadHolder thread_holder;
  for (int i = 0; i < kClients; i++) {
    thread_holder.AddThreadFunctor([&]{
      auto conn = ASSERT_RESULT(Connect());
      ASSERT_OK(conn.ExecuteFormat("SET statement_timeout=$0", kStatementTimeoutMs * 2));
      while (!thread_holder.stop_flag()) {
        // RPCs to different tablets would be made in parallel, so the transaction would obtain
        // locks at a few tablets and kConflict at the rest. PG backend would retry the transaction
        // for a couple of times with sleeps in between, before the statement timesout.
        ASSERT_NOK(conn.Execute("UPDATE foo SET v=1 WHERE k>=1"));
      }
    });
  }

  thread_holder.AddThreadFunctor([&]{
    auto conn = ASSERT_RESULT(Connect());
    ASSERT_OK(conn.ExecuteFormat("SET statement_timeout=$0", kStatementTimeoutMs / 2));
    for (int i = 0; i < kIters; i++) {
      // Since PgClientSession would early abort the above conflicting transactions before the sleep
      // amidst retries in the backend, this statement should get enough window for the updates.
      ASSERT_OK(conn.Execute("UPDATE foo SET v=1 WHERE k>=2"));
    }
  });
  thread_holder.Wait(30s * kTimeMultiplier);
}

// Main thread: Dist write + fast path write
// Issue #30551: fast path write may miss the dist write before it.
// Case: INSERT --> UPDATE
TEST_F(PgOnConflictTest, InconsistentFastPathUpdate) {
  constexpr auto kTimeout = 300s;
  constexpr int kBatchSize = 5000;
  constexpr int kDeleterBatchThreshold = 2;

  auto setup_conn = ASSERT_RESULT(Connect());
  ASSERT_OK(setup_conn.Execute(
      "CREATE TABLE monitor_probe ("
      "  batch_id       BIGINT NOT NULL,"
      "  sequence_num   BIGINT NOT NULL,"
      "  update_payload TEXT,"
      "  PRIMARY KEY ((batch_id, sequence_num) HASH)"
      ")"));

  TestThreadHolder thread_holder;
  std::atomic<int64_t> completed_batches{0};
  std::atomic<int64_t> deleter_last_deleted_batch{-1};

  // Writer: INSERT + UPDATE each row (5000 rows/batch), tracks completed batches.
  thread_holder.AddThreadFunctor(
      [this, &stop = thread_holder.stop_flag(), &completed_batches] {
    auto conn = ASSERT_RESULT(Connect());
    int64_t batch_id = 0;
    while (!stop.load()) {
      for (int seq = 0; seq < kBatchSize && !stop.load(); ++seq) {
        ASSERT_OK(conn.ExecuteFormat(
            "INSERT INTO monitor_probe (batch_id, sequence_num, update_payload) "
            "VALUES ($0, $1, 'inserted') ON CONFLICT (batch_id, sequence_num) DO NOTHING",
            batch_id, seq));
        auto res = ASSERT_RESULT(conn.FetchRows<std::string>(Format(
            "UPDATE monitor_probe SET update_payload = 'updated' "
            "WHERE batch_id = $0 AND sequence_num = $1 RETURNING update_payload",
            batch_id, seq)));
        ASSERT_EQ(res.size(), 1)
            << "UPDATE affected 0 rows (row disappeared): batch=" << batch_id
            << " seq=" << seq;
      }
      completed_batches.store(batch_id + 1);
      LOG(INFO) << "Writer completed batch " << batch_id;
      ++batch_id;
    }
  });

  // Deleter: removes entire batches once writer is 2+ batches ahead.
  thread_holder.AddThreadFunctor(
      [this, &stop = thread_holder.stop_flag(),
       &completed_batches, &deleter_last_deleted_batch] {
    auto conn = ASSERT_RESULT(Connect());
    while (!stop.load()) {
      auto completed = completed_batches.load();
      auto last_deleted = deleter_last_deleted_batch.load();
      auto batch_to_delete = last_deleted + 1;
      if (batch_to_delete < completed &&
          (completed - 1 - last_deleted) >= kDeleterBatchThreshold) {
        // Do not ASSERT that the DELETE is successful.
        // DELETE may fail due to the issue described in #30563.
        auto s = conn.ExecuteFormat(
            "DELETE FROM monitor_probe WHERE batch_id = $0", batch_to_delete);
        if (!s.ok()) {
          LOG(WARNING) << "Delete of batch " << batch_to_delete << " failed: " << s;
          continue;
        }
        deleter_last_deleted_batch.store(batch_to_delete);
        LOG(INFO) << "Deleter completed batch " << batch_to_delete;
      } else {
        SleepFor(10ms);
      }
    }
  });

  thread_holder.WaitAndStop(kTimeout);
}

// The tests below run a batched INSERT ... ON CONFLICT while a PL/pgSQL exception block rolls back
// a subtransaction (#34969). The outer statement must keep its state and must not see the state of
// the statements the rollback undid.

class PgOnConflictReadCommittedTest : public PgOnConflictTest {
 protected:
  void UpdateMiniClusterOptions(ExternalMiniClusterOptions* opts) override {
    PgOnConflictTest::UpdateMiniClusterOptions(opts);
    // Each statement then runs in its own internal subtransaction.
    opts->extra_tserver_flags.push_back("--yb_enable_read_committed_isolation=true");
  }
};

class PgOnConflictSeparateDdlTxnTest : public PgOnConflictTest {
 protected:
  void UpdateMiniClusterOptions(ExternalMiniClusterOptions* opts) override {
    PgOnConflictTest::UpdateMiniClusterOptions(opts);
    // A DDL then runs in its own transaction. The other flags depend on transactional DDL.
    for (const auto* flag : {
        "--enable_object_locking_for_table_locks=false",
        "--ysql_yb_ddl_transaction_block_enabled=false",
        "--ysql_yb_enable_ddl_savepoint_support=false",
        "--ysql_yb_enable_new_relation_fastpath_write_in_txn_blocks=false",
        "--ysql_enable_concurrent_ddl=false"}) {
      opts->extra_tserver_flags.push_back(flag);
    }
  }
};

namespace {

const std::string kSecondTimeError = "cannot affect row a second time";

// Each scenario gets its own schema, so scenarios can share a cluster and reuse names.
Status UseFreshSchema(PGConn* conn, const std::string& name) {
  RETURN_NOT_OK(conn->ExecuteFormat("CREATE SCHEMA $0", name));
  RETURN_NOT_OK(conn->ExecuteFormat("SET search_path = $0", name));
  return conn->Execute("RESET yb_insert_on_conflict_read_batch_size");
}

Status CreateFunction(PGConn* conn, const std::string& signature, const std::string& body) {
  return conn->Execute(
      "CREATE FUNCTION " + signature + " RETURNS INT LANGUAGE plpgsql AS $$ BEGIN " + body +
      " END $$");
}

Result<std::string> Rows(PGConn* conn, const std::string& table) {
  return conn->FetchAllAsString(Format("SELECT * FROM $0 ORDER BY 1", table));
}

// A function in DO UPDATE SET catches an exception. The rollback must keep the outer buffer.
void CheckRollbackInDoUpdate(PGConn* conn) {
  ASSERT_OK(UseFreshSchema(conn, "rollback_in_do_update"));
  ASSERT_OK(conn->Execute("CREATE TABLE t (k INT PRIMARY KEY, v INT)"));
  ASSERT_OK(conn->Execute("INSERT INTO t VALUES (1, 0), (2, 0)"));
  ASSERT_OK(CreateFunction(
      conn, "f(x INT)", "BEGIN RAISE EXCEPTION 'x'; EXCEPTION WHEN OTHERS THEN RETURN x; END;"));
  ASSERT_OK(conn->Execute(
      "INSERT INTO t VALUES (1, 10), (2, 20), (3, 30) "
      "ON CONFLICT (k) DO UPDATE SET v = f(EXCLUDED.v)"));
  ASSERT_EQ(ASSERT_RESULT(Rows(conn, "t")), "1, 10; 2, 20; 3, 30");

  // Same rollback in the DO UPDATE WHERE clause and in RETURNING.
  ASSERT_OK(conn->Fetch(
      "INSERT INTO t VALUES (1, 11), (2, 21), (4, 41) "
      "ON CONFLICT (k) DO UPDATE SET v = EXCLUDED.v WHERE f(t.k) > 1 RETURNING f(v)"));
  ASSERT_EQ(ASSERT_RESULT(Rows(conn, "t")), "1, 10; 2, 21; 3, 30; 4, 41");

  // A statement that fails inside the subtransaction still loses its batch state: COMMIT checks.
  ASSERT_OK(conn->Execute("BEGIN"));
  ASSERT_OK(conn->Execute("SAVEPOINT s"));
  ASSERT_NOK(conn->Execute(
      "INSERT INTO t VALUES (1, 1), (2, 2) "
      "ON CONFLICT (k) DO UPDATE SET v = 1 / (EXCLUDED.v - 1)"));
  ASSERT_OK(conn->Execute("ROLLBACK TO s"));
  ASSERT_OK(conn->Execute("COMMIT"));
}

// A nested INSERT that is rolled back must not leave its keys behind: the outer statement would
// treat them as rows of its own command and skip them, or fail with kSecondTimeError.
void CheckNestedIntentsDropped(PGConn* conn) {
  ASSERT_OK(UseFreshSchema(conn, "nested_intents_dropped"));
  ASSERT_OK(conn->Execute("CREATE TABLE t (k INT PRIMARY KEY, v INT)"));
  ASSERT_OK(CreateFunction(
      conn, "f(x INT)",
      "BEGIN "
      "  INSERT INTO t VALUES (x + 1, 0) ON CONFLICT DO NOTHING; "
      "  RAISE EXCEPTION 'x'; "
      "EXCEPTION WHEN OTHERS THEN NULL; END; "
      "RETURN x;"));
  // With a small batch the outer buffer already exists when later calls of f roll back.
  for (const auto batch_size : {1, 2, 3, 1024}) {
    for (const auto* action : {"DO NOTHING", "(k) DO UPDATE SET v = 1"}) {
      SCOPED_TRACE(Format("batch size $0, action $1", batch_size, action));
      ASSERT_OK(conn->ExecuteFormat(
          "SET yb_insert_on_conflict_read_batch_size = $0", batch_size));
      ASSERT_OK(conn->Execute("DELETE FROM t"));
      ASSERT_OK(conn->ExecuteFormat(
          "INSERT INTO t SELECT f(g), 0 FROM generate_series(1, 6) g ON CONFLICT $0", action));
      ASSERT_EQ(ASSERT_RESULT(Rows(conn, "t")), "1, 0; 2, 0; 3, 0; 4, 0; 5, 0; 6, 0");
    }
  }
  ASSERT_OK(conn->Execute("RESET yb_insert_on_conflict_read_batch_size"));

  // The nested statement runs in the middle of a batch, and its key (2) is still to come.
  ASSERT_OK(conn->Execute("CREATE TABLE u (k INT PRIMARY KEY, v INT)"));
  ASSERT_OK(conn->Execute("INSERT INTO u VALUES (1, 0)"));
  ASSERT_OK(CreateFunction(
      conn, "g()",
      "BEGIN "
      "  INSERT INTO u VALUES (2, 0) ON CONFLICT (k) DO UPDATE SET v = 0; "
      "  RAISE EXCEPTION 'x'; "
      "EXCEPTION WHEN OTHERS THEN NULL; END; "
      "RETURN 7;"));
  ASSERT_OK(conn->Execute(
      "INSERT INTO u VALUES (1, 1), (2, 2) ON CONFLICT (k) DO UPDATE SET v = g()"));
  ASSERT_EQ(ASSERT_RESULT(Rows(conn, "u")), "1, 7; 2, 2");

  // Two arbiter indexes: the rollback must drop the nested keys of both.
  ASSERT_OK(conn->Execute("CREATE TABLE w (k INT PRIMARY KEY, u INT UNIQUE)"));
  ASSERT_OK(CreateFunction(
      conn, "h(x INT)",
      "BEGIN "
      "  INSERT INTO w VALUES (x + 100, x + 1) ON CONFLICT DO NOTHING; "
      "  RAISE EXCEPTION 'x'; "
      "EXCEPTION WHEN OTHERS THEN NULL; END; "
      "RETURN x;"));
  ASSERT_OK(conn->Execute("SET yb_insert_on_conflict_read_batch_size = 2"));
  ASSERT_OK(conn->Execute(
      "INSERT INTO w SELECT h(g), g FROM generate_series(1, 6) g ON CONFLICT DO NOTHING"));
  ASSERT_EQ(ASSERT_RESULT(Rows(conn, "w")), "1, 1; 2, 2; 3, 3; 4, 4; 5, 5; 6, 6");
}

// A nested DO UPDATE fails with kSecondTimeError inside an exception block. The error path must
// not drop the buffer of the outer statement.
void CheckSecondTimeErrorInNestedStatement(PGConn* conn) {
  ASSERT_OK(UseFreshSchema(conn, "second_time_error"));
  ASSERT_OK(conn->Execute("CREATE TABLE t (k INT PRIMARY KEY, v INT)"));
  ASSERT_OK(conn->Execute("CREATE TABLE u (k INT PRIMARY KEY, v INT)"));
  ASSERT_OK(conn->Execute("INSERT INTO t VALUES (1, 0)"));
  // The nested statement proposes one key twice.
  ASSERT_OK(CreateFunction(
      conn, "f()",
      "BEGIN "
      "  INSERT INTO u VALUES (1, 0), (1, 0) ON CONFLICT (k) DO UPDATE SET v = 1; "
      "EXCEPTION WHEN cardinality_violation THEN NULL; END; "
      "RETURN 1;"));
  ASSERT_OK(conn->Execute("INSERT INTO t VALUES (1, 1) ON CONFLICT (k) DO UPDATE SET v = f()"));
  ASSERT_EQ(ASSERT_RESULT(Rows(conn, "t")), "1, 1");
  ASSERT_EQ(ASSERT_RESULT(Rows(conn, "u")), "");

  // The nested statement hits a key (5) that the outer statement inserted earlier in the batch.
  // Only the outer result is checked: whether the nested statement fails is tracked in #39868.
  ASSERT_OK(CreateFunction(
      conn, "g()",
      "BEGIN "
      "  INSERT INTO t VALUES (5, 9) ON CONFLICT (k) DO UPDATE SET v = 9; "
      "EXCEPTION WHEN cardinality_violation THEN NULL; END; "
      "RETURN 7;"));
  ASSERT_OK(conn->Execute(
      "INSERT INTO t VALUES (5, 0), (1, 1) ON CONFLICT (k) DO UPDATE SET v = g()"));
  ASSERT_EQ(ASSERT_RESULT(conn->FetchAllAsString("SELECT k, v FROM t WHERE k = 1")), "1, 7");
  ASSERT_EQ(ASSERT_RESULT(conn->FetchRow<int64_t>("SELECT COUNT(*) FROM t")), 2);
}

// A nested rollback must keep the keys the outer statement itself wrote: a later row of the same
// command with one of those keys is still a duplicate.
void CheckOuterIntentsKept(PGConn* conn) {
  ASSERT_OK(UseFreshSchema(conn, "outer_intents_kept"));
  ASSERT_OK(conn->Execute("CREATE TABLE t (k INT PRIMARY KEY, v INT)"));
  ASSERT_OK(CreateFunction(
      conn, "f()",
      "BEGIN "
      "  INSERT INTO t VALUES (50, 0) ON CONFLICT DO NOTHING; "
      "  RAISE EXCEPTION 'x'; "
      "EXCEPTION WHEN OTHERS THEN NULL; END; "
      "RETURN 1;"));
  ASSERT_OK(conn->Execute("SET yb_insert_on_conflict_read_batch_size = 2"));
  // f() returns key 1 again, after the first batch inserted key 1.
  const std::string kInsert = "INSERT INTO t VALUES (1, 0), (2, 0), (f(), 5), (3, 0) ON CONFLICT ";
  ASSERT_NOK_STR_CONTAINS(conn->Execute(kInsert + "(k) DO UPDATE SET v = 9"), kSecondTimeError);
  ASSERT_EQ(ASSERT_RESULT(Rows(conn, "t")), "");
  ASSERT_OK(conn->Execute(kInsert + "DO NOTHING"));
  ASSERT_EQ(ASSERT_RESULT(Rows(conn, "t")), "1, 0; 2, 0; 3, 0");
  ASSERT_OK(conn->Execute("RESET yb_insert_on_conflict_read_batch_size"));

  // The failed nested statement adds key 5 again (row 2 moves to key 5). Its rollback must not
  // take the outer statement's key 5 with it: the last row must fail as a duplicate of the
  // command, not as a unique violation in DocDB.
  ASSERT_OK(conn->Execute("CREATE TABLE u (k INT PRIMARY KEY, v INT)"));
  ASSERT_OK(conn->Execute("INSERT INTO u VALUES (1, 0), (2, 0)"));
  ASSERT_OK(CreateFunction(
      conn, "g()",
      "BEGIN "
      "  INSERT INTO u VALUES (2, 0) ON CONFLICT (k) DO UPDATE SET k = 5; "
      "EXCEPTION WHEN unique_violation THEN NULL; END; "
      "RETURN 7;"));
  ASSERT_NOK_STR_CONTAINS(
      conn->Execute(
          "INSERT INTO u VALUES (5, 0), (1, 1), (5, 2) ON CONFLICT (k) DO UPDATE SET v = g()"),
      kSecondTimeError);
  ASSERT_EQ(ASSERT_RESULT(Rows(conn, "u")), "1, 0; 2, 0");
}

// A block that ends without an error commits its subtransaction: the keys of its nested statement
// stay. The outer statement skips them, or fails with kSecondTimeError as PostgreSQL does.
void CheckCommittedNestedIntentsKept(PGConn* conn) {
  ASSERT_OK(UseFreshSchema(conn, "committed_nested_intents_kept"));
  ASSERT_OK(conn->Execute("CREATE TABLE t (k INT PRIMARY KEY, v INT)"));
  ASSERT_OK(CreateFunction(
      conn, "f(x INT)",
      "BEGIN "
      "  INSERT INTO t VALUES (x + 1, 100) ON CONFLICT DO NOTHING; "
      "EXCEPTION WHEN OTHERS THEN NULL; END; "
      "RETURN x;"));
  ASSERT_OK(conn->Execute("SET yb_insert_on_conflict_read_batch_size = 2"));
  const std::string kInsert =
      "INSERT INTO t SELECT f(g), 0 FROM generate_series(1, 6) g ON CONFLICT ";
  ASSERT_OK(conn->Execute(kInsert + "DO NOTHING"));
  ASSERT_EQ(
      ASSERT_RESULT(Rows(conn, "t")), "1, 0; 2, 100; 3, 100; 4, 100; 5, 100; 6, 100; 7, 100");
  ASSERT_OK(conn->Execute("DELETE FROM t"));
  ASSERT_NOK_STR_CONTAINS(
      conn->Execute(kInsert + "(k) DO UPDATE SET v = t.v + 1"), kSecondTimeError);
  ASSERT_EQ(ASSERT_RESULT(Rows(conn, "t")), "");
}

// Nested blocks: a rollback drops the keys of its own subtransaction and of the committed
// subtransactions inside it, and nothing else.
void CheckNestedBlocks(PGConn* conn) {
  ASSERT_OK(UseFreshSchema(conn, "nested_blocks"));
  ASSERT_OK(conn->Execute("CREATE TABLE t (k INT PRIMARY KEY, v INT)"));
  // Key 10 belongs to the enclosing block, key 11 to the inner block.
  ASSERT_OK(CreateFunction(
      conn, "f(fail_enclosing BOOL)",
      "BEGIN "
      "  INSERT INTO t VALUES (10, 0) ON CONFLICT DO NOTHING; "
      "  BEGIN "
      "    INSERT INTO t VALUES (11, 0) ON CONFLICT DO NOTHING; "
      "    IF NOT fail_enclosing THEN RAISE EXCEPTION 'inner'; END IF; "
      "  EXCEPTION WHEN OTHERS THEN NULL; END; "
      "  IF fail_enclosing THEN RAISE EXCEPTION 'enclosing'; END IF; "
      "EXCEPTION WHEN OTHERS THEN NULL; END; "
      "RETURN 3;"));
  ASSERT_OK(conn->Execute("SET yb_insert_on_conflict_read_batch_size = 2"));
  const std::string kInsert =
      "INSERT INTO t VALUES (1, 1), (2, 1), (f($0), 1), (10, 1), (11, 1) ON CONFLICT DO NOTHING";

  // The inner block rolls back, the enclosing block commits: the outer statement must skip key
  // 10 and insert key 11.
  ASSERT_OK(conn->ExecuteFormat(kInsert, "false"));
  ASSERT_EQ(ASSERT_RESULT(Rows(conn, "t")), "1, 1; 2, 1; 3, 1; 10, 0; 11, 1");

  // The inner block commits, then the enclosing block rolls back: both keys are free again.
  ASSERT_OK(conn->Execute("DELETE FROM t"));
  ASSERT_OK(conn->ExecuteFormat(kInsert, "true"));
  ASSERT_EQ(ASSERT_RESULT(Rows(conn, "t")), "1, 1; 2, 1; 3, 1; 10, 1; 11, 1");
}

// Three statements deep, and a function that calls itself. Each rollback must drop the state of
// the levels below it only.
void CheckNestedStatements(PGConn* conn) {
  ASSERT_OK(UseFreshSchema(conn, "nested_statements"));
  for (const auto* table : {"a", "b", "c"}) {
    ASSERT_OK(conn->ExecuteFormat("CREATE TABLE $0 (k INT PRIMARY KEY, v INT)", table));
  }
  // Level 3 fails with kSecondTimeError. Level 2 survives it, then its own block may fail.
  ASSERT_OK(CreateFunction(
      conn, "f2()",
      "BEGIN "
      "  INSERT INTO c VALUES (1, 0), (1, 0) ON CONFLICT (k) DO UPDATE SET v = 1; "
      "EXCEPTION WHEN OTHERS THEN NULL; END; "
      "RETURN 2;"));
  ASSERT_OK(CreateFunction(
      conn, "f1(fail BOOL)",
      "BEGIN "
      "  INSERT INTO b VALUES (1, 9) ON CONFLICT (k) DO UPDATE SET v = f2(); "
      "  IF fail THEN RAISE EXCEPTION 'x'; END IF; "
      "EXCEPTION WHEN OTHERS THEN NULL; END; "
      "RETURN 1;"));
  for (const auto fail : {false, true}) {
    SCOPED_TRACE(Format("fail $0", fail));
    ASSERT_OK(conn->Execute("DELETE FROM a"));
    ASSERT_OK(conn->Execute("DELETE FROM b"));
    ASSERT_OK(conn->Execute("INSERT INTO a VALUES (1, 0)"));
    ASSERT_OK(conn->Execute("INSERT INTO b VALUES (1, 0)"));
    ASSERT_OK(conn->ExecuteFormat(
        "INSERT INTO a VALUES (1, 9) ON CONFLICT (k) DO UPDATE SET v = f1($0)",
        fail ? "true" : "false"));
    ASSERT_EQ(ASSERT_RESULT(Rows(conn, "a")), "1, 1");
    ASSERT_EQ(ASSERT_RESULT(Rows(conn, "b")), fail ? "1, 0" : "1, 2");
    ASSERT_EQ(ASSERT_RESULT(Rows(conn, "c")), "");
  }

  // Every level runs the same statement on the same table and rolls it back.
  ASSERT_OK(conn->Execute("CREATE TABLE r (k INT PRIMARY KEY, v INT)"));
  ASSERT_OK(conn->Execute("INSERT INTO r VALUES (1, 0), (2, 0)"));
  ASSERT_OK(CreateFunction(
      conn, "rec(depth INT)",
      "IF depth > 0 THEN "
      "  BEGIN "
      "    INSERT INTO r VALUES (1, 50), (2, 50), (3, 50) "
      "    ON CONFLICT (k) DO UPDATE SET v = 50 + rec(depth - 1); "
      "    RAISE EXCEPTION 'x'; "
      "  EXCEPTION WHEN OTHERS THEN NULL; END; "
      "END IF; "
      "RETURN 1;"));
  ASSERT_OK(conn->Execute(
      "INSERT INTO r VALUES (1, 9), (2, 9), (3, 1) ON CONFLICT (k) DO UPDATE SET v = rec(2)"));
  ASSERT_EQ(ASSERT_RESULT(Rows(conn, "r")), "1, 1; 2, 1; 3, 1");
}

// More than one batched INSERT ... ON CONFLICT is live in the outer statement when the rollback
// happens.
void CheckMultiplePlans(PGConn* conn) {
  ASSERT_OK(UseFreshSchema(conn, "multiple_plans"));
  ASSERT_OK(conn->Execute("CREATE TABLE a (k INT PRIMARY KEY, v INT)"));
  ASSERT_OK(conn->Execute("CREATE TABLE b (k INT PRIMARY KEY, v INT)"));
  ASSERT_OK(conn->Execute("INSERT INTO a VALUES (1, 0), (2, 0), (3, 0)"));
  ASSERT_OK(conn->Execute("INSERT INTO b VALUES (1, 0)"));
  ASSERT_OK(CreateFunction(
      conn, "f()",
      "BEGIN "
      "  INSERT INTO b VALUES (99, 0) ON CONFLICT DO NOTHING; "
      "  RAISE EXCEPTION 'x'; "
      "EXCEPTION WHEN OTHERS THEN RETURN 5; END;"));
  ASSERT_OK(conn->Execute(
      "WITH ins AS ("
      "  INSERT INTO a VALUES (1, 1), (2, 1), (3, 1) "
      "  ON CONFLICT (k) DO UPDATE SET v = f() RETURNING k) "
      "INSERT INTO b SELECT k, 0 FROM ins ON CONFLICT (k) DO UPDATE SET v = f()"));
  ASSERT_EQ(ASSERT_RESULT(Rows(conn, "a")), "1, 5; 2, 5; 3, 5");
  ASSERT_EQ(ASSERT_RESULT(Rows(conn, "b")), "1, 5; 2, 0; 3, 0");

  // RETURNING feeds the outer SELECT row by row, so the INSERT is suspended in the middle of its
  // batch, with rows still in its read cache, each time g rolls back.
  ASSERT_OK(conn->Execute("UPDATE a SET v = 0"));
  ASSERT_OK(CreateFunction(
      conn, "g(x INT)",
      "BEGIN "
      "  INSERT INTO a VALUES (4, 9) ON CONFLICT DO NOTHING; "
      "  RAISE EXCEPTION 'x'; "
      "EXCEPTION WHEN OTHERS THEN RETURN x; END;"));
  ASSERT_EQ(
      ASSERT_RESULT(conn->FetchRow<int64_t>(
          "WITH ins AS ("
          "  INSERT INTO a VALUES (1, 1), (2, 1), (3, 1), (4, 1) "
          "  ON CONFLICT (k) DO UPDATE SET v = EXCLUDED.v RETURNING k) "
          "SELECT COUNT(g(k)) FROM ins")),
      4);
  ASSERT_EQ(ASSERT_RESULT(Rows(conn, "a")), "1, 1; 2, 1; 3, 1; 4, 1");
}

// No nested statement at all: the rollback comes from a function that the INSERT evaluates for
// each row, in a unique expression index, a CHECK constraint and a generated column.
void CheckRollbackInExpression(PGConn* conn) {
  ASSERT_OK(UseFreshSchema(conn, "rollback_in_expression"));
  ASSERT_OK(conn->Execute(
      "CREATE FUNCTION safe_int(s TEXT) RETURNS INT LANGUAGE plpgsql IMMUTABLE AS $$ BEGIN "
      "  RETURN s::INT; "
      "EXCEPTION WHEN OTHERS THEN RETURN NULL; END $$"));
  ASSERT_OK(conn->Execute("CREATE TABLE t (k INT PRIMARY KEY, s TEXT)"));
  ASSERT_OK(conn->Execute("CREATE UNIQUE INDEX t_idx ON t (safe_int(s))"));
  ASSERT_OK(conn->Execute("INSERT INTO t VALUES (1, '10'), (2, 'x')"));
  ASSERT_OK(conn->Execute(
      "INSERT INTO t VALUES (3, '10'), (4, 'y'), (5, '20'), (1, '30') ON CONFLICT DO NOTHING"));
  ASSERT_EQ(ASSERT_RESULT(Rows(conn, "t")), "1, 10; 2, x; 4, y; 5, 20");
  ASSERT_OK(conn->Execute(
      "INSERT INTO t VALUES (6, 'z'), (9, '10'), (7, '40') "
      "ON CONFLICT (safe_int(s)) DO UPDATE SET s = t.s || '!'"));
  ASSERT_EQ(ASSERT_RESULT(Rows(conn, "t")), "1, 10!; 2, x; 4, y; 5, 20; 6, z; 7, 40");

  ASSERT_OK(conn->Execute(
      "CREATE TABLE u ("
      "  k INT PRIMARY KEY,"
      "  s TEXT CHECK (safe_int(s) IS NULL OR safe_int(s) < 100),"
      "  g INT GENERATED ALWAYS AS (COALESCE(safe_int(s), -1)) STORED)"));
  ASSERT_OK(conn->Execute("INSERT INTO u VALUES (1, 'q')"));
  ASSERT_OK(conn->Execute(
      "INSERT INTO u VALUES (1, 'a'), (2, '7'), (3, 'b'), (4, '8') "
      "ON CONFLICT (k) DO UPDATE SET s = EXCLUDED.s"));
  ASSERT_EQ(ASSERT_RESULT(Rows(conn, "u")), "1, a, -1; 2, 7, 7; 3, b, -1; 4, 8, 8");
}

// The rolled-back nested statement changed more than it inserted: it moved a row to a new key, or
// it failed with rows left in its own read cache.
void CheckNestedStatementState(PGConn* conn) {
  ASSERT_OK(UseFreshSchema(conn, "nested_statement_state"));
  ASSERT_OK(conn->Execute("CREATE TABLE t (k INT PRIMARY KEY, v INT)"));
  ASSERT_OK(conn->Execute("INSERT INTO t VALUES (1, 0), (2, 0)"));
  // Row 2 moves to key 7 and back. The outer statement must update row 2 and insert key 7.
  ASSERT_OK(CreateFunction(
      conn, "f()",
      "BEGIN "
      "  INSERT INTO t VALUES (2, 0) ON CONFLICT (k) DO UPDATE SET k = 7; "
      "  RAISE EXCEPTION 'x'; "
      "EXCEPTION WHEN OTHERS THEN NULL; END; "
      "RETURN 1;"));
  ASSERT_OK(conn->Execute(
      "INSERT INTO t VALUES (1, 5), (2, 5), (7, 1) "
      "ON CONFLICT (k) DO UPDATE SET v = t.v + f() + EXCLUDED.v"));
  ASSERT_EQ(ASSERT_RESULT(Rows(conn, "t")), "1, 6; 2, 6; 7, 1");

  // The nested statement fails on its first row, with row 3 still in its read cache.
  ASSERT_OK(conn->Execute("CREATE TABLE u (k INT PRIMARY KEY, v INT)"));
  ASSERT_OK(conn->Execute("INSERT INTO u VALUES (1, 0), (2, 0), (3, 0)"));
  ASSERT_OK(CreateFunction(
      conn, "g()",
      "BEGIN "
      "  INSERT INTO u VALUES (2, 2), (3, 3) "
      "  ON CONFLICT (k) DO UPDATE SET v = 1 / (EXCLUDED.v - 2); "
      "EXCEPTION WHEN division_by_zero THEN NULL; END; "
      "RETURN 7;"));
  ASSERT_OK(conn->Execute("BEGIN"));
  ASSERT_OK(conn->Execute("INSERT INTO u VALUES (1, 1) ON CONFLICT (k) DO UPDATE SET v = g()"));
  ASSERT_OK(conn->Execute("COMMIT"));
  ASSERT_EQ(ASSERT_RESULT(Rows(conn, "u")), "1, 7; 2, 0; 3, 0");
}

// The outer statement itself fails inside a block, after a nested statement committed key 20.
// The next statement of the same transaction must not see anything of the failed one.
void CheckFailedOuterStatement(PGConn* conn) {
  ASSERT_OK(UseFreshSchema(conn, "failed_outer_statement"));
  ASSERT_OK(conn->Execute("CREATE TABLE t (k INT PRIMARY KEY, v INT)"));
  ASSERT_OK(conn->Execute("INSERT INTO t VALUES (1, 0), (2, 0), (3, 0)"));
  ASSERT_OK(CreateFunction(
      conn, "f()",
      "BEGIN "
      "  INSERT INTO t VALUES (20, 0) ON CONFLICT DO NOTHING; "
      "EXCEPTION WHEN OTHERS THEN NULL; END; "
      "RETURN 0;"));
  ASSERT_OK(conn->Execute(
      "DO $$ BEGIN "
      "  BEGIN "
      "    INSERT INTO t VALUES (1, 1), (2, 1), (3, 0) "
      "    ON CONFLICT (k) DO UPDATE SET v = f() + 1 / EXCLUDED.v; "
      "  EXCEPTION WHEN division_by_zero THEN NULL; END; "
      "  INSERT INTO t VALUES (1, 5), (20, 5) ON CONFLICT (k) DO UPDATE SET v = EXCLUDED.v; "
      "END $$"));
  ASSERT_EQ(ASSERT_RESULT(Rows(conn, "t")), "1, 5; 2, 0; 3, 0; 20, 5");
}

// Partitioned table: each partition batches on its own, and the nested statement writes to both.
void CheckPartitionedTable(PGConn* conn) {
  ASSERT_OK(UseFreshSchema(conn, "partitioned_table"));
  ASSERT_OK(conn->Execute("CREATE TABLE t (k INT PRIMARY KEY, v INT) PARTITION BY RANGE (k)"));
  ASSERT_OK(conn->Execute("CREATE TABLE t_low PARTITION OF t FOR VALUES FROM (0) TO (10)"));
  ASSERT_OK(conn->Execute("CREATE TABLE t_high PARTITION OF t FOR VALUES FROM (10) TO (20)"));
  ASSERT_OK(conn->Execute("INSERT INTO t VALUES (1, 0), (2, 0), (11, 0)"));
  ASSERT_OK(CreateFunction(
      conn, "f()",
      "BEGIN "
      "  INSERT INTO t VALUES (12, 9), (3, 9) ON CONFLICT DO NOTHING; "
      "  RAISE EXCEPTION 'x'; "
      "EXCEPTION WHEN OTHERS THEN NULL; END; "
      "RETURN 7;"));
  ASSERT_OK(conn->Execute(
      "INSERT INTO t VALUES (1, 1), (11, 1), (2, 1), (12, 1) "
      "ON CONFLICT (k) DO UPDATE SET v = f()"));
  ASSERT_EQ(ASSERT_RESULT(Rows(conn, "t")), "1, 7; 2, 7; 11, 7; 12, 1");
}

// One rollback for each row of a large statement. Each rollback must drop only its own keys.
void CheckManyRollbacks(PGConn* conn) {
  ASSERT_OK(UseFreshSchema(conn, "many_rollbacks"));
  ASSERT_OK(conn->Execute("CREATE TABLE t (k INT PRIMARY KEY, v INT)"));
  // Every third call commits its key, so the outer statement must skip that key later.
  ASSERT_OK(CreateFunction(
      conn, "f(x INT)",
      "BEGIN "
      "  INSERT INTO t VALUES (x + 1, 1) ON CONFLICT DO NOTHING; "
      "  IF x % 3 <> 0 THEN RAISE EXCEPTION 'x'; END IF; "
      "EXCEPTION WHEN OTHERS THEN NULL; END; "
      "RETURN x;"));
  ASSERT_OK(conn->Execute("SET yb_insert_on_conflict_read_batch_size = 16"));
  ASSERT_OK(conn->Execute(
      "INSERT INTO t SELECT f(g), 0 FROM generate_series(1, 300) g ON CONFLICT DO NOTHING"));
  // Keys 4, 7, ..., 301 come from the calls that committed (v = 1).
  ASSERT_EQ(
      ASSERT_RESULT(conn->FetchAllAsString(
          "SELECT COUNT(*), SUM(v), COUNT(*) FILTER (WHERE v = 1 AND k % 3 <> 1) FROM t")),
      "301, 100, 0");
}

// A DDL fails inside an exception block. Without transactional DDL the DDL error path clears the
// session state before the subtransaction aborts. That clear must keep the outer buffer too.
void CheckFailedDdlInExceptionBlock(PGConn* conn) {
  ASSERT_OK(UseFreshSchema(conn, "failed_ddl_in_exception_block"));
  ASSERT_OK(conn->Execute("CREATE TABLE t (k INT PRIMARY KEY, v INT)"));
  ASSERT_OK(conn->Execute("INSERT INTO t VALUES (1, 0), (2, 0)"));
  ASSERT_OK(CreateFunction(
      conn, "f(x INT)",
      "BEGIN CREATE TABLE t (k INT); EXCEPTION WHEN duplicate_table THEN NULL; END; RETURN x;"));
  ASSERT_OK(conn->Execute(
      "INSERT INTO t VALUES (1, 10), (2, 20), (3, 30) "
      "ON CONFLICT (k) DO UPDATE SET v = f(EXCLUDED.v)"));
  ASSERT_EQ(ASSERT_RESULT(Rows(conn, "t")), "1, 10; 2, 20; 3, 30");
}

void CheckAllSubtxnScenarios(PGConn* conn) {
  ASSERT_NO_FATALS(CheckRollbackInDoUpdate(conn));
  ASSERT_NO_FATALS(CheckNestedIntentsDropped(conn));
  ASSERT_NO_FATALS(CheckSecondTimeErrorInNestedStatement(conn));
  ASSERT_NO_FATALS(CheckOuterIntentsKept(conn));
  ASSERT_NO_FATALS(CheckCommittedNestedIntentsKept(conn));
  ASSERT_NO_FATALS(CheckNestedBlocks(conn));
  ASSERT_NO_FATALS(CheckNestedStatements(conn));
  ASSERT_NO_FATALS(CheckMultiplePlans(conn));
  ASSERT_NO_FATALS(CheckRollbackInExpression(conn));
  ASSERT_NO_FATALS(CheckNestedStatementState(conn));
  ASSERT_NO_FATALS(CheckFailedOuterStatement(conn));
  ASSERT_NO_FATALS(CheckPartitionedTable(conn));
  ASSERT_NO_FATALS(CheckManyRollbacks(conn));
}

} // namespace

TEST_F(PgOnConflictTest, SubtxnRollbackInDoUpdate) {
  auto conn = ASSERT_RESULT(Connect());
  ASSERT_NO_FATALS(CheckRollbackInDoUpdate(&conn));
}

TEST_F(PgOnConflictTest, SubtxnRollbackDropsNestedIntents) {
  auto conn = ASSERT_RESULT(Connect());
  ASSERT_NO_FATALS(CheckNestedIntentsDropped(&conn));
}

TEST_F(PgOnConflictTest, SubtxnRollbackAfterSecondTimeError) {
  auto conn = ASSERT_RESULT(Connect());
  ASSERT_NO_FATALS(CheckSecondTimeErrorInNestedStatement(&conn));
}

TEST_F(PgOnConflictTest, SubtxnRollbackKeepsLiveIntents) {
  auto conn = ASSERT_RESULT(Connect());
  ASSERT_NO_FATALS(CheckOuterIntentsKept(&conn));
  ASSERT_NO_FATALS(CheckCommittedNestedIntentsKept(&conn));
}

TEST_F(PgOnConflictTest, SubtxnRollbackNesting) {
  auto conn = ASSERT_RESULT(Connect());
  ASSERT_NO_FATALS(CheckNestedBlocks(&conn));
  ASSERT_NO_FATALS(CheckNestedStatements(&conn));
  ASSERT_NO_FATALS(CheckMultiplePlans(&conn));
}

TEST_F(PgOnConflictTest, SubtxnRollbackStatementShapes) {
  auto conn = ASSERT_RESULT(Connect());
  ASSERT_NO_FATALS(CheckRollbackInExpression(&conn));
  ASSERT_NO_FATALS(CheckNestedStatementState(&conn));
  ASSERT_NO_FATALS(CheckFailedOuterStatement(&conn));
  ASSERT_NO_FATALS(CheckPartitionedTable(&conn));
  ASSERT_NO_FATALS(CheckManyRollbacks(&conn));
}

// In read committed isolation the outer statement is not in the top-level subtransaction.
TEST_F_EX(PgOnConflictTest, SubtxnRollbackReadCommitted, PgOnConflictReadCommittedTest) {
  auto conn = ASSERT_RESULT(Connect());
  ASSERT_EQ(ASSERT_RESULT(conn.FetchRow<std::string>("SHOW transaction_isolation")),
            "read committed");
  ASSERT_NO_FATALS(CheckAllSubtxnScenarios(&conn));
}

TEST_F(PgOnConflictTest, SubtxnRollbackFailedDdl) {
  auto conn = ASSERT_RESULT(Connect());
  ASSERT_NO_FATALS(CheckFailedDdlInExceptionBlock(&conn));
}

// Release builds default to transactional DDL, which skips the DDL error path under test.
TEST_F_EX(PgOnConflictTest, SubtxnRollbackFailedDdlInSeparateTxn, PgOnConflictSeparateDdlTxnTest) {
  auto conn = ASSERT_RESULT(Connect());
  ASSERT_EQ(ASSERT_RESULT(conn.FetchRow<std::string>("SHOW yb_ddl_transaction_block_enabled")),
            "off");
  ASSERT_NO_FATALS(CheckFailedDdlInExceptionBlock(&conn));
}

} // namespace pgwrapper
} // namespace yb
