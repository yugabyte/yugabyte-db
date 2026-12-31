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

#include "yb/cdc/cdc_service.pb.h"
#include "yb/cdc/cdc_service.proxy.h"
#include "yb/client/async_rpc.h"
#include "yb/client/client.h"
#include "yb/client/client-test-util.h"
#include "yb/client/snapshot_test_util.h"
#include "yb/common/ddl_mode-test-util.h"
#include "yb/rpc/rpc_controller.h"
#include "yb/util/backoff_waiter.h"
#include "yb/util/physical_time.h"
#include "yb/util/status_log.h"
#include "yb/util/timestamp.h"
#include "yb/yql/pgwrapper/libpq_test_base.h"
#include "yb/yql/pgwrapper/libpq_utils.h"

DECLARE_bool(ysql_yb_enable_new_relation_fastpath_write_in_txn_blocks);
DECLARE_bool(ysql_cdcsdk_enable_old_namespace_streams);

METRIC_DECLARE_counter(skip_intents_writes);

namespace yb {
namespace pgwrapper {

class SkipIntentsMetricTest : public pgwrapper::LibPqTestBase {
 protected:
  void UpdateMiniClusterOptions(ExternalMiniClusterOptions* options) override {
    ToggleDDLMode(options->extra_master_flags, /* use_legacy = */ false);
    // Needed for RC tests
    options->extra_master_flags.emplace_back("--yb_enable_read_committed_isolation=true");

    ToggleDDLMode(options->extra_tserver_flags, /* use_legacy = */ false);
    // Needed for RC tests
    options->extra_tserver_flags.emplace_back("--yb_enable_read_committed_isolation=true");

    options->extra_tserver_flags.emplace_back(
        "--ysql_yb_enable_new_relation_fastpath_write_in_txn_blocks=true");

    // Off by default in debug builds. Needed for DDL after a savepoint.
    for (auto* flags : {&options->extra_master_flags, &options->extra_tserver_flags}) {
      flags->emplace_back("--ysql_yb_enable_ddl_savepoint_support=true");
    }

    // Set a high max batch size to ensure metric tests stay reliable.
    // If the batch size is too low, inserting rows into a single table might
    // get split across multiple batches. This could cause our ASSERT_GE(..., 2)
    // metric checks to pass using only the main table's writes, masking a bug
    // if the optimization failed to apply to the table's indexes.
    options->extra_tserver_flags.emplace_back("--ysql_session_max_batch_size=100000");

  }

  Result<int64_t> GetSkipIntentsCount() {
    int64_t result = 0;
    for (auto* tserver : cluster_->tserver_daemons()) {
      auto count_res = tserver->GetMetric<int64>(
          &METRIC_ENTITY_server, "yb.tabletserver", &METRIC_skip_intents_writes,
          "value");
      // The metric might not be instantiated on a tablet server if it hasn't
      // handled any relevant operations yet, causing GetMetric to return NotFound.
      // We gracefully treat NotFound as a count of 0.
      if (count_res.ok()) {
        result += *count_res;
      } else if (!count_res.status().IsNotFound()) {
        RETURN_NOT_OK(count_res);
      }
    }
    return result;
  }
};

// Fixture for tests whose outcome must not depend on the isolation level. The parameter is the
// value for default_transaction_isolation. Serializable is left out: the optimization does not
// apply to it inside a transaction block, so those tests would assert something different.
class SkipIntentsIsolationTest : public SkipIntentsMetricTest,
                                 public ::testing::WithParamInterface<const char*> {
 protected:
  Result<PGConn> ConnectAtIsolation() {
    auto conn = VERIFY_RESULT(Connect());
    RETURN_NOT_OK(conn.ExecuteFormat("SET default_transaction_isolation TO '$0'", GetParam()));
    return conn;
  }
};

// gtest only accepts alphanumerics and underscores in an instantiated test name.
std::string IsolationSuffix(const ::testing::TestParamInfo<const char*>& info) {
  std::string name;
  for (const char* c = info.param; *c; ++c) {
    name += (*c == ' ') ? '_' : *c;
  }
  return name;
}

INSTANTIATE_TEST_SUITE_P(, SkipIntentsIsolationTest,
    ::testing::Values("READ COMMITTED", "REPEATABLE READ"), IsolationSuffix);

class SkipIntentsBasicTest : public SkipIntentsMetricTest,
                            public ::testing::WithParamInterface<const char*> {
};

namespace {

// Whether the optimization applies to a relation created inside an explicit transaction block at
// this isolation level. Serializable is the only one left out: it carries no read time, so its
// operations cannot be pointed at in_txn_limit, and the optimization stays
// restricted to a top-level statement, which is the whole transaction and has no later read.
bool SkipIntentsAppliesInTxnBlock(const char* isolation_level) {
  return strcmp(isolation_level, "SERIALIZABLE") != 0;
}

}  // namespace

TEST_P(SkipIntentsBasicTest, TestCTASMetricsWithIsolation) {
  const char* isolation_level = GetParam();
  auto conn = ASSERT_RESULT(Connect());

  // Set the isolation level for this specific test run
  ASSERT_OK(conn.ExecuteFormat("SET default_transaction_isolation TO '$0'", isolation_level));

  auto initial_writes = ASSERT_RESULT(GetSkipIntentsCount());

  // Step 1: Create source table, which is also a CTAS
  ASSERT_OK(conn.Execute("CREATE TABLE source_tb AS SELECT generate_series(1, 100) AS id"));
  auto interim_writes = ASSERT_RESULT(GetSkipIntentsCount());

  // Step 2: Execute another CTAS
  ASSERT_OK(conn.Execute("CREATE TABLE target_tb AS SELECT * FROM source_tb"));
  auto final_writes = ASSERT_RESULT(GetSkipIntentsCount());

  LOG(INFO) << CURRENT_TEST_NAME() << ": Isolation: " << isolation_level << " | Writes: "
            << initial_writes << " -> "
            << interim_writes << " -> "
            << final_writes;

  ASSERT_GT(interim_writes, initial_writes);
  ASSERT_GT(final_writes, interim_writes);
}

TEST_P(SkipIntentsBasicTest, TestAlterTableRewriteMetrics) {
  const char* isolation_level = GetParam();
  auto conn = ASSERT_RESULT(Connect());

  // 1. Set isolation level and enable optimization
  ASSERT_OK(conn.ExecuteFormat("SET default_transaction_isolation TO '$0'", isolation_level));

  // 2. Setup: Create a table and populate it with data
  ASSERT_OK(conn.Execute("CREATE TABLE rewrite_test (id INT PRIMARY KEY, val INT)"));
  ASSERT_OK(conn.Execute("INSERT INTO rewrite_test SELECT g, g FROM generate_series(1, 100) g"));

  // 3. Capture baseline before the rewrite
  // We capture after the INSERT so we only measure the ALTER TABLE impact
  auto initial_writes = ASSERT_RESULT(GetSkipIntentsCount());

  // 4. Trigger Rewrite: Change INT to TEXT
  // This forces Postgres to create a transient heap and rewrite every row
  ASSERT_OK(conn.Execute("ALTER TABLE rewrite_test ALTER COLUMN val TYPE TEXT"));

  // 5. Capture final metrics
  auto final_writes = ASSERT_RESULT(GetSkipIntentsCount());

  LOG(INFO) << CURRENT_TEST_NAME() << ": Isolation: " << isolation_level << " | Writes: "
            << initial_writes << " -> "
            << final_writes;

  // 6. Assertions
  // The rewrite should have skipped intents for the new transient heap
  ASSERT_GT(final_writes, initial_writes);
}

TEST_P(SkipIntentsBasicTest, TestAddPKRewriteMetrics) {
  const char* isolation_level = GetParam();
  auto conn = ASSERT_RESULT(Connect());

  ASSERT_OK(conn.ExecuteFormat("SET default_transaction_isolation TO '$0'", isolation_level));

  // 1. Setup: Create a table without a PK and add data
  ASSERT_OK(conn.Execute("CREATE TABLE add_pk_test (id INT, val INT)"));
  ASSERT_OK(conn.Execute("INSERT INTO add_pk_test SELECT g, g FROM generate_series(1, 100) g"));

  auto initial_writes = ASSERT_RESULT(GetSkipIntentsCount());

  // 2. Trigger Rewrite: Add Primary Key
  // YSQL will create a new transient table with the new PK schema and backfill it.
  ASSERT_OK(conn.Execute("ALTER TABLE add_pk_test ADD PRIMARY KEY (id)"));

  auto final_writes = ASSERT_RESULT(GetSkipIntentsCount());

  LOG(INFO) << CURRENT_TEST_NAME() << ": Isolation: " << isolation_level
            << " | Writes: " << initial_writes << " -> " << final_writes;

  // The rewrite should skip intents for the transient heap writes
  ASSERT_GT(final_writes, initial_writes);
}

TEST_P(SkipIntentsBasicTest, TestDropPKRewriteMetrics) {
  const char* isolation_level = GetParam();
  auto conn = ASSERT_RESULT(Connect());

  ASSERT_OK(conn.ExecuteFormat("SET default_transaction_isolation TO '$0'", isolation_level));

  // 1. Setup: Create a table WITH a PK and add data
  ASSERT_OK(conn.Execute("CREATE TABLE drop_pk_test (id INT PRIMARY KEY, val INT)"));
  ASSERT_OK(conn.Execute("INSERT INTO drop_pk_test SELECT g, g FROM generate_series(1, 100) g"));

  auto initial_writes = ASSERT_RESULT(GetSkipIntentsCount());

  // 2. Trigger Rewrite: Drop Primary Key
  // This removes the physical clustering by ID and moves data to a non-PK heap (ybrowid).
  ASSERT_OK(conn.Execute("ALTER TABLE drop_pk_test DROP CONSTRAINT drop_pk_test_pkey"));

  auto final_writes = ASSERT_RESULT(GetSkipIntentsCount());

  LOG(INFO) << CURRENT_TEST_NAME() << ": Isolation: " << isolation_level
            << " | Writes: " << initial_writes << " -> " << final_writes;

  ASSERT_GT(final_writes, initial_writes);
}

TEST_P(SkipIntentsBasicTest, TestVolatileDefaultRewriteMetrics) {
  const char* isolation_level = GetParam();
  auto conn = ASSERT_RESULT(Connect());

  ASSERT_OK(conn.ExecuteFormat("SET default_transaction_isolation TO '$0'", isolation_level));

  // 1. Setup
  ASSERT_OK(conn.Execute("CREATE TABLE volatile_test (id INT PRIMARY KEY)"));
  ASSERT_OK(conn.Execute("INSERT INTO volatile_test SELECT g FROM generate_series(1, 1000) g"));

  auto initial_writes = ASSERT_RESULT(GetSkipIntentsCount());

  // 2. Trigger Rewrite: Add column with a VOLATILE default
  // Because random() is different for every row, YB must physically rewrite the table.
  ASSERT_OK(conn.Execute("ALTER TABLE volatile_test ADD COLUMN val FLOAT DEFAULT random()"));

  auto final_writes = ASSERT_RESULT(GetSkipIntentsCount());

  LOG(INFO) << CURRENT_TEST_NAME() << ": Isolation: " << isolation_level
            << " | Writes: " << initial_writes << " -> " << final_writes;

  ASSERT_GT(final_writes, initial_writes);
}

TEST_P(SkipIntentsBasicTest, TestVolatileAlterRewriteMetrics) {
  const char* isolation_level = GetParam();
  auto conn = ASSERT_RESULT(Connect());

  ASSERT_OK(conn.ExecuteFormat("SET default_transaction_isolation TO '$0'", isolation_level));

  // 1. Setup: Create 4 tables with 1000 rows each
  for (int i = 1; i <= 4; ++i) {
    ASSERT_OK(conn.ExecuteFormat("CREATE TABLE rewrite_t$0 (id INT PRIMARY KEY, val INT)", i));
    ASSERT_OK(conn.ExecuteFormat(
        "INSERT INTO rewrite_t$0 SELECT g, g FROM generate_series(1, 1000) g", i));
  }

  // Capture baseline before the rewrites
  auto baseline_writes = ASSERT_RESULT(GetSkipIntentsCount());

  // 2. Trigger Rewrites
  // Adding a column with a volatile default (random()) forces Yugabyte to
  // create a new physical table and copy all existing rows into it.
  for (int i = 1; i <= 4; ++i) {
    ASSERT_OK(conn.ExecuteFormat(
        "ALTER TABLE rewrite_t$0 ADD COLUMN extra_val FLOAT DEFAULT random()", i));
  }

  auto final_writes = ASSERT_RESULT(GetSkipIntentsCount());

  LOG(INFO) << CURRENT_TEST_NAME() << ": Isolation: " << isolation_level
            << " | writes: " << baseline_writes
            << " -> " << final_writes;

  // 3. Assertions
  // Each ALTER TABLE should have contributed to the skip count.
  // We expect at least +4 (one for each table rewrite).
  ASSERT_GE(final_writes, baseline_writes + 4);

  // 4. Data Integrity Check
  // Ensure the volatile column was actually populated
  auto val = ASSERT_RESULT(conn.FetchRow<double>("SELECT extra_val FROM rewrite_t1 LIMIT 1"));
  ASSERT_GE(val, 0.0);
}

TEST_P(SkipIntentsBasicTest, TestMultiIndexRewriteMetrics) {
  const char* isolation_level = GetParam();
  // TODO(#34412): A concurrent CREATE INDEX commits between backfill phases. Under
  // serializable isolation YBCCommitTransaction takes the transaction's first snapshot
  // after PreCommit_CheckForSerializationFailure has run, leaving an unprepared
  // SERIALIZABLEXACT that trips an assertion in ReleasePredicateLocks in debug builds.
  if (strcmp(isolation_level, "SERIALIZABLE") == 0) {
    GTEST_SKIP() << "Concurrent CREATE INDEX asserts under serializable isolation";
  }
  auto conn = ASSERT_RESULT(Connect());

  ASSERT_OK(conn.ExecuteFormat("SET default_transaction_isolation TO '$0'", isolation_level));

  // 1. Setup: Create table with 1000 rows and 5 secondary indexes
  ASSERT_OK(conn.Execute(
      "CREATE TABLE index_stress_test (id INT PRIMARY KEY, "
      "c1 INT, c2 INT, c3 INT, c4 INT, c5 INT)"));

  ASSERT_OK(conn.Execute(
      "INSERT INTO index_stress_test SELECT g, g, g, g, g, g "
      "FROM generate_series(1, 1000) g"));

  for (int i = 1; i <= 5; ++i) {
    ASSERT_OK(conn.ExecuteFormat("CREATE INDEX idx$0 ON index_stress_test(c$0)", i));
  }

  // Capture baseline after setup is complete
  auto baseline_writes = ASSERT_RESULT(GetSkipIntentsCount());

  // 2. Trigger Rewrite: Adding a column with a volatile default (random())
  // This forces a physical rewrite of the heap AND a rebuild/backfill of all 5 indexes.
  ASSERT_OK(conn.Execute(
      "ALTER TABLE index_stress_test ADD COLUMN volatile_col FLOAT DEFAULT random()"));

  auto final_writes = ASSERT_RESULT(GetSkipIntentsCount());

  LOG(INFO) << CURRENT_TEST_NAME() << ": Isolation: " << isolation_level
            << " | writes: " << baseline_writes
            << " -> " << final_writes;

  // 3. Assertions
  // We expect a significant jump in the skip count.
  // Ideally: +1 (Heap) + 5 (Indexes) = at least 6 skip-intents batches.
  ASSERT_GE(final_writes, baseline_writes + 6);

  // 4. Verification
  auto count = ASSERT_RESULT(conn.FetchRow<PGUint64>("SELECT count(*) FROM index_stress_test"));
  ASSERT_EQ(count, 1000);
}

TEST_P(SkipIntentsBasicTest, TestCreateLikeInsertMetrics) {
  const char* isolation_level = GetParam();
  // TODO(#34412): A concurrent CREATE INDEX commits between backfill phases. Under
  // serializable isolation YBCCommitTransaction takes the transaction's first snapshot
  // after PreCommit_CheckForSerializationFailure has run, leaving an unprepared
  // SERIALIZABLEXACT that trips an assertion in ReleasePredicateLocks in debug builds.
  if (strcmp(isolation_level, "SERIALIZABLE") == 0) {
    GTEST_SKIP() << "Concurrent CREATE INDEX asserts under serializable isolation";
  }
  auto conn = ASSERT_RESULT(Connect());

  ASSERT_OK(conn.ExecuteFormat("SET default_transaction_isolation TO '$0'", isolation_level));

  // 1. Setup Source Table with 1000 rows and an index
  ASSERT_OK(conn.Execute("CREATE TABLE source_tbl (id INT PRIMARY KEY, val INT)"));
  ASSERT_OK(conn.Execute("CREATE INDEX idx_source ON source_tbl(val)"));
  ASSERT_OK(conn.Execute("INSERT INTO source_tbl SELECT g, g FROM generate_series(1, 1000) g"));

  auto initial_writes = ASSERT_RESULT(GetSkipIntentsCount());

  // 2. Perform Clone in a single Transaction
  // We use BEGIN/COMMIT to ensure the CREATE and INSERT share the same transaction context
  ASSERT_OK(conn.Execute("BEGIN"));

  // This triggers internal scans (index builds) which should NOT disable the optimization
  ASSERT_OK(conn.Execute("CREATE TABLE clone_tbl (LIKE source_tbl INCLUDING ALL)"));

  // This is the heavy write operation that should trigger Skip Intents
  ASSERT_OK(conn.Execute("INSERT INTO clone_tbl SELECT * FROM source_tbl"));

  ASSERT_OK(conn.Execute("COMMIT"));

  auto final_writes = ASSERT_RESULT(GetSkipIntentsCount());

  LOG(INFO) << CURRENT_TEST_NAME() << ": Isolation: " << isolation_level
            << " | Writes: " << initial_writes << " -> " << final_writes;

  // 3. Assertions
  if (SkipIntentsAppliesInTxnBlock(isolation_level)) {
    // final_writes should be at least initial_writes + 2 (1 for heap, 1 for index)
    ASSERT_GE(final_writes, initial_writes + 2);
  } else {
    ASSERT_EQ(initial_writes, 0);
    ASSERT_EQ(final_writes, initial_writes);
  }

  // 4. Verify data integrity

  auto count = ASSERT_RESULT(conn.FetchRow<PGUint64>("SELECT count(*) FROM clone_tbl"));
  ASSERT_EQ(count, 1000);
}

TEST_P(SkipIntentsBasicTest, TestIsolationLevelBehavior) {
  const char* isolation_level = GetParam();
  auto conn = ASSERT_RESULT(Connect());

  ASSERT_OK(conn.ExecuteFormat("SET default_transaction_isolation TO '$0'", isolation_level));

  auto baseline_writes = ASSERT_RESULT(GetSkipIntentsCount());

  ASSERT_OK(conn.Execute("BEGIN"));
  ASSERT_OK(conn.Execute("CREATE TABLE iso_test (id INT PRIMARY KEY)"));
  ASSERT_OK(conn.Execute("INSERT INTO iso_test SELECT g FROM generate_series(1, 100) g"));
  ASSERT_OK(conn.Execute("COMMIT"));

  auto final_writes = ASSERT_RESULT(GetSkipIntentsCount());

  LOG(INFO) << CURRENT_TEST_NAME() << ": Isolation: " << isolation_level
            << " | Writes: " << baseline_writes << " -> " << final_writes;

  if (SkipIntentsAppliesInTxnBlock(isolation_level)) {
    // Optimization should trigger here
    ASSERT_GT(final_writes, baseline_writes);
  } else {
    // For Serializable, we expect optimization to be OFF
    ASSERT_EQ(final_writes, baseline_writes);
  }
}

TEST_P(SkipIntentsBasicTest, TestChainedOperationsInTxnBlock) {
  const char* isolation_level = GetParam();
  auto conn = ASSERT_RESULT(Connect());

  ASSERT_OK(conn.ExecuteFormat("SET default_transaction_isolation TO '$0'", isolation_level));

  auto baseline_writes = ASSERT_RESULT(GetSkipIntentsCount());

  ASSERT_OK(conn.Execute("BEGIN"));

  // 1. CREATE TABLE
  ASSERT_OK(conn.Execute("CREATE TABLE chained_tb (id INT PRIMARY KEY, val INT)"));

  // 2. INSERT
  ASSERT_OK(conn.Execute("INSERT INTO chained_tb SELECT g, g % 10 FROM generate_series(1, 100) g"));
  auto writes_after_insert = ASSERT_RESULT(GetSkipIntentsCount());

  // 3. CREATE MV
  ASSERT_OK(conn.Execute(
      "CREATE MATERIALIZED VIEW chained_mv AS SELECT val, count(*) FROM chained_tb GROUP BY val"));
  auto writes_after_create_mv = ASSERT_RESULT(GetSkipIntentsCount());

  // 4. More INSERT
  ASSERT_OK(conn.Execute(
      "INSERT INTO chained_tb SELECT g, g % 10 FROM generate_series(101, 150) g"));
  auto writes_after_dml = ASSERT_RESULT(GetSkipIntentsCount());

  // 5. REFRESH MV
  ASSERT_OK(conn.Execute("REFRESH MATERIALIZED VIEW chained_mv"));
  auto writes_after_refresh = ASSERT_RESULT(GetSkipIntentsCount());

  ASSERT_OK(conn.Execute("COMMIT"));

  LOG(INFO) << CURRENT_TEST_NAME() << ": Isolation: " << isolation_level
            << " | baseline: " << baseline_writes
            << ", after insert: " << writes_after_insert
            << ", after create mv: " << writes_after_create_mv
            << ", after dml: " << writes_after_dml
            << ", after refresh mv: " << writes_after_refresh;

  if (SkipIntentsAppliesInTxnBlock(isolation_level)) {
    ASSERT_GT(writes_after_insert, baseline_writes);
    ASSERT_GT(writes_after_create_mv, writes_after_insert);
    ASSERT_GT(writes_after_dml, writes_after_create_mv);
    ASSERT_GT(writes_after_refresh, writes_after_dml);
  } else {
    ASSERT_EQ(writes_after_insert, baseline_writes);
    ASSERT_EQ(writes_after_create_mv, baseline_writes);
    ASSERT_EQ(writes_after_dml, baseline_writes);
    ASSERT_EQ(writes_after_refresh, baseline_writes);
  }

  auto tb_count = ASSERT_RESULT(conn.FetchRow<PGUint64>("SELECT count(*) FROM chained_tb"));
  ASSERT_EQ(tb_count, 150);

  auto mv_count = ASSERT_RESULT(conn.FetchRow<PGUint64>(
      "SELECT sum(count)::bigint FROM chained_mv"));
  ASSERT_EQ(mv_count, 150);
}

TEST_P(SkipIntentsBasicTest, TestChainedCreateIndexInTxnBlock) {
  const char* isolation_level = GetParam();
  auto conn = ASSERT_RESULT(Connect());

  ASSERT_OK(conn.ExecuteFormat("SET default_transaction_isolation TO '$0'", isolation_level));

  auto baseline_writes = ASSERT_RESULT(GetSkipIntentsCount());

  ASSERT_OK(conn.Execute("BEGIN"));

  // 1. CREATE TABLE
  ASSERT_OK(conn.Execute("CREATE TABLE chained_idx_tb (id INT, val INT)"));

  // 2. INSERT
  ASSERT_OK(conn.Execute(
      "INSERT INTO chained_idx_tb SELECT g, g % 10 FROM generate_series(1, 100) g"));
  auto writes_after_insert = ASSERT_RESULT(GetSkipIntentsCount());

  // 3. CREATE INDEX
  ASSERT_OK(conn.Execute("CREATE INDEX ON chained_idx_tb(val)"));
  auto writes_after_create_idx = ASSERT_RESULT(GetSkipIntentsCount());

  // 4. More INSERT
  ASSERT_OK(conn.Execute(
      "INSERT INTO chained_idx_tb SELECT g, g % 10 FROM generate_series(101, 150) g"));
  auto writes_after_dml = ASSERT_RESULT(GetSkipIntentsCount());

  ASSERT_OK(conn.Execute("COMMIT"));

  LOG(INFO) << CURRENT_TEST_NAME() << ": Isolation: " << isolation_level
            << " | baseline: " << baseline_writes
            << " -> after_insert: " << writes_after_insert
            << " -> after_create_idx: " << writes_after_create_idx
            << " -> after_dml: " << writes_after_dml;

  if (SkipIntentsAppliesInTxnBlock(isolation_level)) {
    ASSERT_GT(writes_after_insert, baseline_writes);
    // Inside a transaction block an implicitly concurrent CREATE INDEX is transparently
    // turned into a non-concurrent one (see ProcessUtilitySlow's T_IndexStmt case). A
    // non-concurrent build populates the index from this backend through ybcinbuild, and
    // those writes target an index relation created by this transaction, so they take the
    // skip intents path. (A concurrent build would instead be backfilled by DocDB itself
    // and would contribute nothing to this metric.)
    ASSERT_GT(writes_after_create_idx, writes_after_insert);
    ASSERT_GT(writes_after_dml, writes_after_create_idx);
  } else {
    ASSERT_EQ(writes_after_insert, baseline_writes);
    ASSERT_EQ(writes_after_create_idx, baseline_writes);
    ASSERT_EQ(writes_after_dml, baseline_writes);
  }

  auto tb_count = ASSERT_RESULT(conn.FetchRow<PGUint64>("SELECT count(*) FROM chained_idx_tb"));
  ASSERT_EQ(tb_count, 150);
}

TEST_P(SkipIntentsBasicTest, TestChainedAlterTableInTxnBlock) {
  const char* isolation_level = GetParam();
  auto conn = ASSERT_RESULT(Connect());

  ASSERT_OK(conn.ExecuteFormat("SET default_transaction_isolation TO '$0'", isolation_level));

  auto baseline_writes = ASSERT_RESULT(GetSkipIntentsCount());

  ASSERT_OK(conn.Execute("BEGIN"));

  // 1. CREATE TABLE
  ASSERT_OK(conn.Execute("CREATE TABLE chained_alter_tb (id INT, val INT)"));

  // 2. INSERT
  ASSERT_OK(conn.Execute(
      "INSERT INTO chained_alter_tb SELECT g, g % 10 FROM generate_series(1, 100) g"));
  auto writes_after_insert = ASSERT_RESULT(GetSkipIntentsCount());

  // 3. ALTER TABLE
  ASSERT_OK(conn.Execute(
      "ALTER TABLE chained_alter_tb ADD COLUMN gen_val INT GENERATED ALWAYS AS (val * 2) STORED"));
  auto writes_after_alter = ASSERT_RESULT(GetSkipIntentsCount());

  // 4. More INSERT
  ASSERT_OK(conn.Execute(
      "INSERT INTO chained_alter_tb (id, val) SELECT g, g % 10 FROM generate_series(101, 150) g"));
  auto writes_after_dml = ASSERT_RESULT(GetSkipIntentsCount());

  ASSERT_OK(conn.Execute("COMMIT"));

  LOG(INFO) << CURRENT_TEST_NAME() << ": Isolation: " << isolation_level
            << " | baseline: " << baseline_writes
            << " -> after_insert: " << writes_after_insert
            << " -> after_alter: " << writes_after_alter
            << " -> after_dml: " << writes_after_dml;

  if (SkipIntentsAppliesInTxnBlock(isolation_level)) {
    ASSERT_GT(writes_after_insert, baseline_writes);
    // Adding a stored generated column rewrites the table into a new relfilenode created by
    // this same transaction, so every copied row is written via the fastpath.
    ASSERT_GT(writes_after_alter, writes_after_insert);
    ASSERT_GT(writes_after_dml, writes_after_alter);
  } else {
    ASSERT_EQ(writes_after_insert, baseline_writes);
    ASSERT_EQ(writes_after_alter, baseline_writes);
    ASSERT_EQ(writes_after_dml, baseline_writes);
  }

  auto tb_count = ASSERT_RESULT(conn.FetchRow<PGUint64>("SELECT count(*) FROM chained_alter_tb"));
  ASSERT_EQ(tb_count, 150);
}

TEST_P(SkipIntentsBasicTest, TestChainedDropIdentityInTxnBlock) {
  const char* isolation_level = GetParam();
  auto conn = ASSERT_RESULT(Connect());

  ASSERT_OK(conn.ExecuteFormat("SET default_transaction_isolation TO '$0'", isolation_level));

  auto baseline_writes = ASSERT_RESULT(GetSkipIntentsCount());

  ASSERT_OK(conn.Execute("BEGIN"));

  // 1. CREATE TABLE
  ASSERT_OK(conn.Execute(
      "CREATE TABLE chained_ident_tb (id INT GENERATED ALWAYS AS IDENTITY, val INT)"));

  // 2. INSERT
  ASSERT_OK(conn.Execute("INSERT INTO chained_ident_tb (val) SELECT generate_series(1, 100)"));
  auto writes_after_insert = ASSERT_RESULT(GetSkipIntentsCount());

  // 3. ALTER TABLE DROP IDENTITY
  // ADD IDENTITY, SET IDENTITY, and DROP IDENTITY do NOT cause a table rewrite.
  // They are purely metadata operations (catalog changes) that create/drop/modify
  // the internal sequence and update the pg_attribute catalog entry.
  // Because they don't cause a table rewrite, they neither create a new relfilenode
  // nor write any row of the user table, so the INSERT that follows still targets a
  // relfilenode created earlier in this transaction and stays on the fastpath.
  ASSERT_OK(conn.Execute("ALTER TABLE chained_ident_tb ALTER COLUMN id DROP IDENTITY"));
  auto writes_after_alter = ASSERT_RESULT(GetSkipIntentsCount());

  // 4. More INSERT
  ASSERT_OK(conn.Execute(
      "INSERT INTO chained_ident_tb (id, val) SELECT g, g FROM generate_series(101, 150) g"));
  auto writes_after_dml = ASSERT_RESULT(GetSkipIntentsCount());

  ASSERT_OK(conn.Execute("COMMIT"));

  LOG(INFO) << CURRENT_TEST_NAME() << ": Isolation: " << isolation_level
            << " | baseline: " << baseline_writes
            << " -> after_insert: " << writes_after_insert
            << " -> after_alter: " << writes_after_alter
            << " -> after_dml: " << writes_after_dml;

  if (SkipIntentsAppliesInTxnBlock(isolation_level)) {
    ASSERT_GT(writes_after_insert, baseline_writes);
    // DROP IDENTITY writes no row of the user table, so the count is unchanged.
    ASSERT_EQ(writes_after_alter, writes_after_insert);
    ASSERT_GT(writes_after_dml, writes_after_alter);
  }

  auto tb_count = ASSERT_RESULT(conn.FetchRow<PGUint64>("SELECT count(*) FROM chained_ident_tb"));
  ASSERT_EQ(tb_count, 150);
}

TEST_P(SkipIntentsBasicTest, TestChainedForeignKeyInTxnBlock) {
  const char* isolation_level = GetParam();
  auto conn = ASSERT_RESULT(Connect());

  ASSERT_OK(conn.ExecuteFormat("SET default_transaction_isolation TO '$0'", isolation_level));

  auto baseline_writes = ASSERT_RESULT(GetSkipIntentsCount());

  ASSERT_OK(conn.Execute("BEGIN"));

  // 1. CREATE TABLES
  ASSERT_OK(conn.Execute("CREATE TABLE chained_fk_parent (id INT PRIMARY KEY, val INT)"));
  ASSERT_OK(conn.Execute(
      "CREATE TABLE chained_fk_child (id INT PRIMARY KEY, "
      "parent_id INT REFERENCES chained_fk_parent(id), val INT)"));

  // 2. INSERT INTO PARENT
  ASSERT_OK(conn.Execute(
      "INSERT INTO chained_fk_parent SELECT g, g FROM generate_series(1, 100) g"));
  auto writes_after_parent_insert = ASSERT_RESULT(GetSkipIntentsCount());

  // 3. INSERT INTO CHILD (triggers a referential integrity read on parent)
  ASSERT_OK(conn.Execute(
      "INSERT INTO chained_fk_child SELECT g, g, g FROM generate_series(1, 50) g"));
  auto writes_after_child_insert = ASSERT_RESULT(GetSkipIntentsCount());

  // 4. More INSERT INTO PARENT
  ASSERT_OK(conn.Execute(
      "INSERT INTO chained_fk_parent SELECT g, g FROM generate_series(101, 150) g"));
  auto writes_after_second_parent_insert = ASSERT_RESULT(GetSkipIntentsCount());

  ASSERT_OK(conn.Execute("COMMIT"));

  LOG(INFO) << CURRENT_TEST_NAME() << ": Isolation: " << isolation_level
            << " | baseline: " << baseline_writes
            << " -> after_parent_insert: " << writes_after_parent_insert
            << " -> after_child_insert: " << writes_after_child_insert
            << " -> after_second_parent_insert: " << writes_after_second_parent_insert;

  if (SkipIntentsAppliesInTxnBlock(isolation_level)) {
    ASSERT_GT(writes_after_parent_insert, baseline_writes);
    // The child insert's foreign key check reads the parent rows that were written via
    // the fastpath, and its own writes still take the fastpath.
    ASSERT_GT(writes_after_child_insert, writes_after_parent_insert);
    ASSERT_GT(writes_after_second_parent_insert, writes_after_child_insert);
  } else {
    ASSERT_EQ(writes_after_parent_insert, baseline_writes);
    ASSERT_EQ(writes_after_child_insert, baseline_writes);
    ASSERT_EQ(writes_after_second_parent_insert, baseline_writes);
  }

  auto tb_count = ASSERT_RESULT(conn.FetchRow<PGUint64>("SELECT count(*) FROM chained_fk_child"));
  ASSERT_EQ(tb_count, 50);
}

TEST_P(SkipIntentsBasicTest, TestPartitionedTableMetrics) {
  const char* isolation_level = GetParam();
  auto conn = ASSERT_RESULT(Connect());

  ASSERT_OK(conn.ExecuteFormat("SET default_transaction_isolation TO '$0'", isolation_level));

  auto baseline_writes = ASSERT_RESULT(GetSkipIntentsCount());

  ASSERT_OK(conn.Execute("BEGIN"));
  ASSERT_OK(conn.Execute("CREATE TABLE part_tb (id INT, val INT) PARTITION BY RANGE (id)"));
  ASSERT_OK(conn.Execute(
      "CREATE TABLE part_tb_p1 PARTITION OF part_tb FOR VALUES FROM (1) TO (100)"));
  ASSERT_OK(conn.Execute(
      "CREATE TABLE part_tb_p2 PARTITION OF part_tb FOR VALUES FROM (100) TO (200)"));

  ASSERT_OK(conn.Execute("INSERT INTO part_tb SELECT g, g FROM generate_series(1, 199) g"));
  auto writes_after_insert = ASSERT_RESULT(GetSkipIntentsCount());
  ASSERT_OK(conn.Execute("COMMIT"));

  LOG(INFO) << CURRENT_TEST_NAME() << ": Isolation: " << isolation_level
            << " | baseline: " << baseline_writes
            << " -> writes_after_insert: " << writes_after_insert;

  if (SkipIntentsAppliesInTxnBlock(isolation_level)) {
    ASSERT_GT(writes_after_insert, baseline_writes);
  } else {
    ASSERT_EQ(writes_after_insert, baseline_writes);
  }

  auto count = ASSERT_RESULT(conn.FetchRow<PGUint64>("SELECT count(*) FROM part_tb"));
  ASSERT_EQ(count, 199);
}

INSTANTIATE_TEST_SUITE_P(, SkipIntentsBasicTest,
    ::testing::Values("READ COMMITTED", "REPEATABLE READ", "SERIALIZABLE")
);

using RefreshParams = std::tuple<const char*, bool>; // <IsolationLevel, IsConcurrent>

class SkipIntentsMatViewTest : public SkipIntentsMetricTest,
                               public ::testing::WithParamInterface<RefreshParams> {
};

TEST_P(SkipIntentsMatViewTest, TestRefreshMetrics) {
  auto [isolation_level, is_concurrent] = GetParam();
  auto conn = ASSERT_RESULT(Connect());

  // 1. Setup Session
  ASSERT_OK(conn.ExecuteFormat("SET default_transaction_isolation TO '$0'", isolation_level));

  // 2. Initial Setup: Table -> MatView -> Unique Index
  ASSERT_OK(conn.Execute(
      "CREATE TABLE base_table AS SELECT g AS id, g % 10 AS val FROM generate_series(1, 1000) g"));
  ASSERT_OK(conn.Execute(
      "CREATE MATERIALIZED VIEW test_mv AS SELECT val, count(*) FROM base_table GROUP BY val"));

  // 3. Capture baseline AFTER setup but BEFORE create unique index.
  auto initial_writes = ASSERT_RESULT(GetSkipIntentsCount());

  // Concurrent refresh requires a unique index on the MatView
  ASSERT_OK(conn.Execute("CREATE UNIQUE INDEX NONCONCURRENTLY test_mv_idx ON test_mv (val)"));

  // 4. Capture baseline AFTER create unique index but BEFORE refresh
  auto interim_writes = ASSERT_RESULT(GetSkipIntentsCount());

  ASSERT_GT(initial_writes, 0);
  // The index is on a relation that existed before its transaction, so it is not built on the
  // fastpath.
  ASSERT_EQ(interim_writes, initial_writes);

  // 5. Refresh the View
  std::string cmd = "REFRESH MATERIALIZED VIEW ";
  if (is_concurrent) cmd += "CONCURRENTLY ";
  cmd += "test_mv";

  LOG(INFO) << "Running: " << cmd << " with isolation: " << isolation_level;
  ASSERT_OK(conn.Execute(cmd));

  // 6. Verify Metrics
  auto final_writes = ASSERT_RESULT(GetSkipIntentsCount());

  LOG(INFO) << CURRENT_TEST_NAME() << ": Isolation: " << isolation_level
            << ", is_concurrent: " << is_concurrent
            << " | Writes: "
            << initial_writes << " -> "
            << interim_writes << " -> "
            << final_writes;

  if (!is_concurrent) {
    // Non-concurrent: Uses "Hidden Table + Swap". Should trigger skip-intents.
    ASSERT_GT(final_writes, initial_writes)
        << "Expected skip-intents for standard REFRESH (Hidden Table path)";
  } else {
    // Concurrent: Uses DML (Diff/Merge) on temp tables and existing table.
    // Should NOT trigger skip-intents.
    ASSERT_EQ(final_writes, interim_writes);
  }
}

INSTANTIATE_TEST_SUITE_P(, SkipIntentsMatViewTest,
    ::testing::Combine(
        ::testing::Values("READ COMMITTED", "REPEATABLE READ", "SERIALIZABLE"),
        ::testing::Bool() // true = concurrent, false = non-concurrent
    )
);

class SkipIntentsPublicationTest : public SkipIntentsMetricTest {
 protected:
  void UpdateMiniClusterOptions(ExternalMiniClusterOptions* options) override {
    SkipIntentsMetricTest::UpdateMiniClusterOptions(options);
    // Disable old namespace-level CDCSDK so that only the publication-based
    // check gates skip-intents, without a master RPC fallback.
    options->extra_tserver_flags.emplace_back(
        "--ysql_cdcsdk_enable_old_namespace_streams=false");
  }
};

TEST_F(SkipIntentsPublicationTest, TestSkipIntentsDisabledWithPublication) {
  auto conn = ASSERT_RESULT(Connect());

  // Step 1: Baseline - CTAS should use skip-intents when no publication exists.
  ASSERT_OK(conn.Execute("CREATE TABLE base_t1 AS SELECT generate_series(1, 100) AS id"));
  auto writes_after_baseline = ASSERT_RESULT(GetSkipIntentsCount());
  ASSERT_GT(writes_after_baseline, 0)
      << "CTAS should use skip-intents when no publication exists";

  // Step 2: Create a publication - this should disable skip-intents for
  // subsequent DDL in the same database.
  ASSERT_OK(conn.Execute("CREATE PUBLICATION test_pub FOR ALL TABLES"));

  auto writes_before_pub_ctas = ASSERT_RESULT(GetSkipIntentsCount());

  // CTAS while a publication exists should NOT use skip-intents.
  ASSERT_OK(conn.Execute("CREATE TABLE pub_t1 AS SELECT generate_series(1, 100) AS id"));
  auto writes_after_pub_ctas = ASSERT_RESULT(GetSkipIntentsCount());

  LOG(INFO) << "With publication: " << writes_before_pub_ctas
            << " -> " << writes_after_pub_ctas;
  ASSERT_EQ(writes_after_pub_ctas, writes_before_pub_ctas)
      << "CTAS should NOT use skip-intents when a publication exists";

  // Step 3: Drop the publication - skip-intents should be re-enabled.
  ASSERT_OK(conn.Execute("DROP PUBLICATION test_pub"));

  auto writes_before_drop_ctas = ASSERT_RESULT(GetSkipIntentsCount());

  ASSERT_OK(conn.Execute("CREATE TABLE nopub_t1 AS SELECT generate_series(1, 100) AS id"));
  auto writes_after_drop_ctas = ASSERT_RESULT(GetSkipIntentsCount());

  LOG(INFO) << "After drop publication: " << writes_before_drop_ctas
            << " -> " << writes_after_drop_ctas;
  ASSERT_GT(writes_after_drop_ctas, writes_before_drop_ctas)
      << "CTAS should use skip-intents after publication is dropped";
}

TEST_F(SkipIntentsPublicationTest, TestSkipIntentsDisabledWithPublicationInTxnBlock) {
  auto conn = ASSERT_RESULT(Connect());
  ASSERT_OK(conn.Execute("SET default_transaction_isolation TO 'READ COMMITTED'"));

  // Create a publication.
  ASSERT_OK(conn.Execute("CREATE PUBLICATION test_pub FOR ALL TABLES"));

  auto writes_before = ASSERT_RESULT(GetSkipIntentsCount());

  // Run a CREATE TABLE + INSERT inside a transaction block while a publication
  // exists.  Neither the table creation nor the inserts should use skip-intents.
  ASSERT_OK(conn.Execute("BEGIN"));
  ASSERT_OK(conn.Execute("CREATE TABLE txn_pub_t1 (id INT PRIMARY KEY)"));
  ASSERT_OK(conn.Execute(
      "INSERT INTO txn_pub_t1 SELECT g FROM generate_series(1, 100) g"));
  ASSERT_OK(conn.Execute("COMMIT"));

  auto writes_after = ASSERT_RESULT(GetSkipIntentsCount());

  LOG(INFO) << "Txn block with publication: " << writes_before
            << " -> " << writes_after;
  ASSERT_EQ(writes_after, writes_before)
      << "Skip-intents should be disabled inside txn block when publication exists";

  // Now drop the publication and retry the same pattern.
  ASSERT_OK(conn.Execute("DROP PUBLICATION test_pub"));

  auto writes_before_nopub = ASSERT_RESULT(GetSkipIntentsCount());

  ASSERT_OK(conn.Execute("BEGIN"));
  ASSERT_OK(conn.Execute("CREATE TABLE txn_nopub_t1 (id INT PRIMARY KEY)"));
  ASSERT_OK(conn.Execute(
      "INSERT INTO txn_nopub_t1 SELECT g FROM generate_series(1, 100) g"));
  ASSERT_OK(conn.Execute("COMMIT"));

  auto writes_after_nopub = ASSERT_RESULT(GetSkipIntentsCount());

  LOG(INFO) << "Txn block without publication: " << writes_before_nopub
            << " -> " << writes_after_nopub;
  ASSERT_GT(writes_after_nopub, writes_before_nopub)
      << "Skip-intents should work inside txn block when no publication exists";
}

class SkipIntentsCDCSDKTest : public SkipIntentsMetricTest {
 protected:
  void UpdateMiniClusterOptions(ExternalMiniClusterOptions* options) override {
    SkipIntentsMetricTest::UpdateMiniClusterOptions(options);
    // Explicitly enable old namespace-level CDCSDK (it is enabled by default,
    // but just to be explicit for this test).
    options->extra_tserver_flags.emplace_back(
        "--ysql_cdcsdk_enable_old_namespace_streams=true");
  }
};

TEST_F(SkipIntentsCDCSDKTest, TestSkipIntentsDisabledWithLegacyCDCStream) {
  auto conn = ASSERT_RESULT(Connect());

  // Step 1: Baseline - CTAS should use skip-intents when no CDC stream exists.
  ASSERT_OK(conn.Execute("CREATE TABLE base_t1 AS SELECT generate_series(1, 100) AS id"));
  auto writes_after_baseline = ASSERT_RESULT(GetSkipIntentsCount());
  ASSERT_GT(writes_after_baseline, 0)
      << "CTAS should use skip-intents when no CDC stream exists";

  // Step 2: Create a legacy CDC stream on the yugabyte database.
  auto client = ASSERT_RESULT(cluster_->CreateClient());
  auto cdc_proxy = std::make_unique<cdc::CDCServiceProxy>(
      &client->proxy_cache(),
      cluster_->master(0)->bound_rpc_addr());

  cdc::CreateCDCStreamRequestPB req;
  cdc::CreateCDCStreamResponsePB resp;
  rpc::RpcController rpc;
  rpc.set_timeout(MonoDelta::FromSeconds(30));

  req.set_namespace_name("yugabyte");
  req.set_record_type(cdc::CHANGE);
  req.set_checkpoint_type(cdc::EXPLICIT);
  req.set_record_format(cdc::CDCRecordFormat::PROTO);
  req.set_source_type(cdc::CDCSDK);

  ASSERT_OK(cdc_proxy->CreateCDCStream(req, &resp, &rpc));
  ASSERT_FALSE(resp.has_error()) << "Failed to create CDC stream: "
                                 << resp.error().status().ShortDebugString();

  auto writes_before_cdc_ctas = ASSERT_RESULT(GetSkipIntentsCount());

  // CTAS while a CDC stream exists should NOT use skip-intents.
  ASSERT_OK(conn.Execute("CREATE TABLE cdc_t1 AS SELECT generate_series(1, 100) AS id"));
  auto writes_after_cdc_ctas = ASSERT_RESULT(GetSkipIntentsCount());

  LOG(INFO) << "With legacy CDC stream: " << writes_before_cdc_ctas
            << " -> " << writes_after_cdc_ctas;
  ASSERT_EQ(writes_after_cdc_ctas, writes_before_cdc_ctas)
      << "CTAS should NOT use skip-intents when a legacy CDC stream exists";
}

/*
 * Reads of a relation created in the current transaction vs skip-intents.
 * Reading such a relation - standalone, from a modifying CTE, or from a self
 * referencing INSERT..SELECT - must neither disable the optimization for later
 * statements nor produce an anomaly, because fastpath operations read at
 * in_txn_limit. Only a subtransaction (an explicit SAVEPOINT or a
 * PL/pgSQL EXCEPTION block) still disables the optimization, since writes to the
 * regular db cannot be rolled back.
 */
class SkipIntentsSameTxnCreatedRelationTest : public SkipIntentsIsolationTest {
 protected:
  void UpdateMiniClusterOptions(ExternalMiniClusterOptions* options) override {
    SkipIntentsMetricTest::UpdateMiniClusterOptions(options);
    options->extra_tserver_flags.emplace_back("--ysql_bypass_anonymous_savepoint_ddl_check=false");
  }
};

INSTANTIATE_TEST_SUITE_P(, SkipIntentsSameTxnCreatedRelationTest,
    ::testing::Values("READ COMMITTED", "REPEATABLE READ"), IsolationSuffix);

TEST_P(SkipIntentsSameTxnCreatedRelationTest, SelectBetweenInsertsStillSkips) {
  auto conn = ASSERT_RESULT(ConnectAtIsolation());

  ASSERT_OK(conn.Execute("BEGIN"));
  ASSERT_OK(conn.Execute("CREATE TABLE si_txn_select_relax (id INT PRIMARY KEY)"));
  auto m0 = ASSERT_RESULT(GetSkipIntentsCount());
  ASSERT_OK(conn.Execute(
      "INSERT INTO si_txn_select_relax SELECT g FROM generate_series(1, 40) g"));
  auto m1 = ASSERT_RESULT(GetSkipIntentsCount());
  ASSERT_GT(m1, m0) << "First INSERT in txn should use skip-intents";

  ASSERT_EQ(
      ASSERT_RESULT(conn.FetchRow<PGUint64>("SELECT count(*) FROM si_txn_select_relax")),
      40);
  auto m2 = ASSERT_RESULT(GetSkipIntentsCount());
  ASSERT_EQ(m2, m1) << "Plain SELECT should not change skip-intents write metric";

  ASSERT_OK(conn.Execute(
      "INSERT INTO si_txn_select_relax SELECT g FROM generate_series(41, 80) g"));
  auto m3 = ASSERT_RESULT(GetSkipIntentsCount());
  ASSERT_GT(m3, m2) << "Second INSERT after standalone SELECT should still use skip-intents";

  ASSERT_OK(conn.Execute("COMMIT"));

  auto n = ASSERT_RESULT(conn.FetchRow<PGUint64>("SELECT count(*) FROM si_txn_select_relax"));
  ASSERT_EQ(n, 80);
}

TEST_P(SkipIntentsSameTxnCreatedRelationTest, ModifyingCteStillSkips) {
  auto conn = ASSERT_RESULT(ConnectAtIsolation());

  ASSERT_OK(conn.Execute("BEGIN"));
  ASSERT_OK(conn.Execute("CREATE TABLE si_mcte_guard (id INT PRIMARY KEY)"));
  ASSERT_OK(conn.Execute("INSERT INTO si_mcte_guard VALUES (1)"));
  auto m_after_seed = ASSERT_RESULT(GetSkipIntentsCount());

  ASSERT_EQ(ASSERT_RESULT(conn.FetchRow<PGUint64>(
                "WITH w AS (INSERT INTO si_mcte_guard VALUES (2) RETURNING 1) "
                "SELECT count(*) FROM si_mcte_guard")),
            1);
  ASSERT_EQ(ASSERT_RESULT(conn.FetchRow<PGUint64>("SELECT count(*) FROM si_mcte_guard")),
            2);
  auto m_after_mcte_select = ASSERT_RESULT(GetSkipIntentsCount());

  ASSERT_OK(conn.Execute("INSERT INTO si_mcte_guard VALUES (3)"));
  auto m_after_tail_insert = ASSERT_RESULT(GetSkipIntentsCount());

  ASSERT_OK(conn.Execute("COMMIT"));

  LOG(INFO) << "skip_intents_writes: after seed " << m_after_seed
            << ", after modifying-CTE SELECT " << m_after_mcte_select
            << ", after tail INSERT " << m_after_tail_insert;

  ASSERT_GT(m_after_mcte_select, m_after_seed);
  ASSERT_GT(m_after_tail_insert, m_after_mcte_select);

  auto n = ASSERT_RESULT(conn.FetchRow<PGUint64>("SELECT count(*) FROM si_mcte_guard"));
  ASSERT_EQ(n, 3);
}

TEST_P(SkipIntentsSameTxnCreatedRelationTest, SelfInsertSelectStillSkips) {
  auto conn = ASSERT_RESULT(ConnectAtIsolation());

  ASSERT_OK(conn.Execute("BEGIN"));
  ASSERT_OK(conn.Execute("CREATE TABLE si_self_ins (id INT PRIMARY KEY)"));
  ASSERT_OK(conn.Execute(
      "INSERT INTO si_self_ins SELECT g FROM generate_series(1, 25) g"));
  auto m_after_seed = ASSERT_RESULT(GetSkipIntentsCount());

  ASSERT_OK(conn.Execute("INSERT INTO si_self_ins SELECT id + 100 FROM si_self_ins"));
  auto m_after_self_scan_insert = ASSERT_RESULT(GetSkipIntentsCount());

  ASSERT_OK(conn.Execute("INSERT INTO si_self_ins VALUES (99999)"));
  auto m_after_tail_insert = ASSERT_RESULT(GetSkipIntentsCount());

  ASSERT_OK(conn.Execute("COMMIT"));

  LOG(INFO) << "skip_intents_writes: after seed " << m_after_seed
            << ", after INSERT..SELECT self " << m_after_self_scan_insert
            << ", after tail INSERT " << m_after_tail_insert;

  ASSERT_GT(m_after_self_scan_insert, m_after_seed);
  ASSERT_GT(m_after_tail_insert, m_after_self_scan_insert);

  auto n = ASSERT_RESULT(conn.FetchRow<PGUint64>("SELECT count(*) FROM si_self_ins"));
  ASSERT_EQ(n, 51);
}

TEST_P(SkipIntentsSameTxnCreatedRelationTest, ExceptionBlockDisablesFollowingInsert) {
  auto conn = ASSERT_RESULT(ConnectAtIsolation());

  ASSERT_OK(conn.Execute("BEGIN"));
  ASSERT_OK(conn.Execute("CREATE TABLE si_exc_guard (id INT PRIMARY KEY)"));
  ASSERT_OK(conn.Execute(
      "INSERT INTO si_exc_guard SELECT g FROM generate_series(1, 25) g"));
  auto m_after_seed = ASSERT_RESULT(GetSkipIntentsCount());

  // A PL/pgSQL block with EXCEPTION creates an internal savepoint (subtransaction)
  ASSERT_OK(conn.Execute(
      "DO $$ BEGIN\n"
      "  INSERT INTO si_exc_guard VALUES (99);\n"
      "EXCEPTION WHEN OTHERS THEN\n"
      "  NULL;\n"
      "END $$;"));
  auto m_after_exc_block = ASSERT_RESULT(GetSkipIntentsCount());

  ASSERT_OK(conn.Execute("INSERT INTO si_exc_guard VALUES (99999)"));
  auto m_after_tail_insert = ASSERT_RESULT(GetSkipIntentsCount());

  ASSERT_OK(conn.Execute("COMMIT"));

  LOG(INFO) << "skip_intents_writes: after seed " << m_after_seed
            << ", after exception block " << m_after_exc_block
            << ", after tail INSERT " << m_after_tail_insert;

  ASSERT_EQ(m_after_exc_block, m_after_seed)
      << "INSERT inside an EXCEPTION block uses a subtransaction, which disables skip-intents";
  ASSERT_EQ(m_after_tail_insert, m_after_exc_block)
      << "INSERT after an EXCEPTION block should not use skip-intents";

  auto n = ASSERT_RESULT(conn.FetchRow<PGUint64>("SELECT count(*) FROM si_exc_guard"));
  ASSERT_EQ(n, 27);
}

TEST_P(SkipIntentsSameTxnCreatedRelationTest, ExplicitSavepointDisablesOptimization) {
  auto conn = ASSERT_RESULT(ConnectAtIsolation());

  ASSERT_OK(conn.Execute("BEGIN"));
  ASSERT_OK(conn.Execute("CREATE TABLE si_sp_guard (id INT PRIMARY KEY)"));
  ASSERT_OK(conn.Execute(
      "INSERT INTO si_sp_guard SELECT g FROM generate_series(1, 25) g"));
  auto m_after_seed = ASSERT_RESULT(GetSkipIntentsCount());

  ASSERT_OK(conn.Execute("SAVEPOINT sp1"));
  ASSERT_OK(conn.Execute("INSERT INTO si_sp_guard VALUES (99)"));
  auto m_after_sp_insert = ASSERT_RESULT(GetSkipIntentsCount());

  ASSERT_OK(conn.Execute("ROLLBACK TO SAVEPOINT sp1"));

  ASSERT_OK(conn.Execute("INSERT INTO si_sp_guard VALUES (99999)"));
  auto m_after_tail_insert = ASSERT_RESULT(GetSkipIntentsCount());

  ASSERT_OK(conn.Execute("COMMIT"));

  LOG(INFO) << "skip_intents_writes: after seed " << m_after_seed
            << ", after savepoint insert " << m_after_sp_insert
            << ", after tail INSERT " << m_after_tail_insert;

  ASSERT_EQ(m_after_sp_insert, m_after_seed)
      << "INSERT after SAVEPOINT uses a subtransaction, which disables skip-intents";
  ASSERT_EQ(m_after_tail_insert, m_after_sp_insert)
      << "INSERT after SAVEPOINT / ROLLBACK TO SAVEPOINT should not use skip-intents";

  auto n = ASSERT_RESULT(conn.FetchRow<PGUint64>("SELECT count(*) FROM si_sp_guard"));
  ASSERT_EQ(n, 26);
}

class SkipIntentsSafetyTest : public SkipIntentsMetricTest {
 protected:
  void UpdateMiniClusterOptions(ExternalMiniClusterOptions* options) override {
    SkipIntentsMetricTest::UpdateMiniClusterOptions(options);
    options->extra_tserver_flags.emplace_back(
        "--ysql_yb_enable_new_relation_fastpath_write_in_txn_blocks=false");
  }
};

TEST_F(SkipIntentsSafetyTest, TestTopLevelConditions) {
  auto conn = ASSERT_RESULT(Connect());
  ASSERT_OK(conn.Execute("SET default_transaction_isolation TO 'READ COMMITTED'"));

  // 1. Explicit transaction block (!IsTransactionBlock() == false)
  LOG(INFO) << "Explicit transaction block";
  auto writes_before = ASSERT_RESULT(GetSkipIntentsCount());
  ASSERT_OK(conn.Execute("BEGIN"));
  ASSERT_OK(conn.Execute("CREATE TABLE si_safety_txn (id INT PRIMARY KEY)"));
  ASSERT_OK(conn.Execute("INSERT INTO si_safety_txn SELECT g FROM generate_series(1, 10) g"));
  ASSERT_OK(conn.Execute("COMMIT"));
  auto writes_after = ASSERT_RESULT(GetSkipIntentsCount());
  ASSERT_EQ(writes_after, writes_before)
      << "Optimization should be disabled in explicit transaction block";

  // 2. Subtransaction (GetCurrentTransactionNestLevel() != 1)
  // Tested via PL/pgSQL block with EXCEPTION which creates a subtransaction
  // We don't swallow errors here, to make sure the table creation and insert actually run.
  // Note: this requires ysql_yb_enable_ddl_savepoint_support=true, which the fixture sets,
  // because the EXCEPTION clause causes the BEGIN block to execute inside a subtransaction, so
  // DDL inside it requires savepoint support.
  LOG(INFO) << "Subtransaction";
  ASSERT_OK(conn.Execute(
      "DO $$ BEGIN\n"
      "  CREATE TABLE si_safety_subtxn (id INT PRIMARY KEY);\n"
      "  INSERT INTO si_safety_subtxn SELECT g FROM generate_series(1, 10) g;\n"
      "EXCEPTION WHEN unique_violation THEN\n"
      "  NULL;\n"
      "END $$;"));
  auto writes_after_subtxn = ASSERT_RESULT(GetSkipIntentsCount());
  ASSERT_EQ(writes_after_subtxn, writes_after)
      << "Optimization should be disabled in a subtransaction";

  // 3. Triggers (YbGetTriggerDepth() > 0)
  LOG(INFO) << "Triggers";
  ASSERT_OK(conn.Execute("CREATE TABLE si_safety_base (id INT PRIMARY KEY)"));
  ASSERT_OK(conn.Execute(
      "CREATE OR REPLACE FUNCTION trig_func() RETURNS TRIGGER AS $$\n"
      "BEGIN\n"
      "  CREATE TABLE si_safety_trig (id INT PRIMARY KEY);\n"
      "  INSERT INTO si_safety_trig SELECT g FROM generate_series(1, 10) g;\n"
      "  RETURN NEW;\n"
      "END; $$ LANGUAGE plpgsql;"));
  ASSERT_OK(conn.Execute(
      "CREATE TRIGGER test_trig AFTER INSERT ON si_safety_base\n"
      "FOR EACH ROW EXECUTE PROCEDURE trig_func();"));

  auto writes_before_trig = ASSERT_RESULT(GetSkipIntentsCount());
  ASSERT_OK(conn.Execute("INSERT INTO si_safety_base VALUES (1)"));
  auto writes_after_trig = ASSERT_RESULT(GetSkipIntentsCount());
  ASSERT_EQ(writes_after_trig, writes_before_trig)
      << "Optimization should be disabled inside a trigger";
}

// Runs DDL autonomously, in a transaction of its own, by turning ysql_yb_ddl_transaction_block_
// enabled off. That flag is off by default in fastdebug builds and on in release, so it and the
// two flags whose validators require it are all set explicitly here to get the same behaviour
// either way.
class SkipIntentsAutonomousDdlTest : public SkipIntentsMetricTest {
 protected:
  void UpdateMiniClusterOptions(ExternalMiniClusterOptions* options) override {
    // Deliberately does not chain to SkipIntentsMetricTest, which turns DDL transaction blocks on.
    LibPqTestBase::UpdateMiniClusterOptions(options);

    for (auto* flags : {&options->extra_master_flags, &options->extra_tserver_flags}) {
      ToggleDDLMode(*flags, /* use_legacy = */ true);
    }

    // Keep each CTAS in a single write batch so the metric comparisons below are exact.
    options->extra_tserver_flags.emplace_back("--ysql_session_max_batch_size=100000");
  }

  // Asserts that the CTAS wrote every row and that it did not take the write fastpath, which is
  // the precondition for the code path these tests cover: the relation is still one the current
  // transaction created, so read_at_in_txn_limit is set, but skip_intents is not. If this
  // assertion ever fails the test has stopped covering that path.
  void VerifyCtasBypassedFastpath(
      PGConn* conn, const std::string& table, int64_t writes_before, int64_t writes_after) {
    LOG(INFO) << CURRENT_TEST_NAME() << " | skip_intents_writes: " << writes_before << " -> "
              << writes_after;
    ASSERT_EQ(writes_after, writes_before)
        << "A non-top-level CTAS must not use the write fastpath if transactional DDL disabled";

    auto rows = ASSERT_RESULT(conn->FetchRows<int32_t>(
        Format("SELECT id FROM $0 ORDER BY id", table)));
    ASSERT_EQ(rows.size(), 100);
    ASSERT_EQ(rows.front(), 1);
    ASSERT_EQ(rows.back(), 100);
  }

  struct FlipScenarioResult {
    // What each probe call saw, keyed by the row it ran for.
    std::vector<std::tuple<int32_t, int64_t>> probes;
    // skip_intents_writes attributable to the CTAS.
    int64_t fastpath_writes = 0;
  };

  // Runs a top-level CTAS whose target list function turns the optimization off partway through.
  // Uses its own connection so that yb_enable_new_relation_fastpath_write can be set before any
  // query has run in the transaction, which its check hook requires. `suffix` keeps the objects of
  // separate runs apart.
  Result<FlipScenarioResult> RunMidStatementFlipScenario(
      const std::string& suffix, bool fastpath_enabled) {
    auto conn = VERIFY_RESULT(Connect());
    RETURN_NOT_OK(conn.ExecuteFormat(
        "SET yb_enable_new_relation_fastpath_write = $0", fastpath_enabled ? "on" : "off"));

    RETURN_NOT_OK(conn.ExecuteFormat("CREATE TABLE flip_src_$0 (id INT PRIMARY KEY)", suffix));
    RETURN_NOT_OK(conn.ExecuteFormat(
        "INSERT INTO flip_src_$0 SELECT generate_series(1, 3)", suffix));
    RETURN_NOT_OK(conn.ExecuteFormat(
        "CREATE TABLE flip_log_$0 (id INT PRIMARY KEY, seen BIGINT)", suffix));

    RETURN_NOT_OK(conn.ExecuteFormat(
        "CREATE FUNCTION flip_probe_$0(v INT) RETURNS INT AS $$$$\n"
        "DECLARE c BIGINT;\n"
        "BEGIN\n"
        "  IF v = 2 THEN\n"
        "    BEGIN\n"
        "      -- Inside this subtransaction IsTransactionBlock() is true, so the read below is\n"
        "      -- not top level and latches the optimization off for the rest of the txn.\n"
        "      SELECT count(*) INTO c FROM flip_target_$0;\n"
        "    EXCEPTION WHEN OTHERS THEN NULL;\n"
        "    END;\n"
        "  END IF;\n"
        "  SELECT count(*) INTO c FROM flip_target_$0;\n"
        "  INSERT INTO flip_log_$0 VALUES (v, c);\n"
        "  RETURN v;\n"
        "END; $$$$ LANGUAGE plpgsql VOLATILE;", suffix));

    const auto writes_before = VERIFY_RESULT(GetSkipIntentsCount());
    RETURN_NOT_OK(conn.ExecuteFormat(
        "CREATE TABLE flip_target_$0 AS "
        "SELECT flip_probe_$0(id) AS k FROM (SELECT id FROM flip_src_$0 ORDER BY id) s", suffix));
    const auto writes_after = VERIFY_RESULT(GetSkipIntentsCount());

    FlipScenarioResult result;
    result.fastpath_writes = writes_after - writes_before;
    result.probes = VERIFY_RESULT((conn.FetchRows<int32_t, int64_t>(
        Format("SELECT id, seen FROM flip_log_$0 ORDER BY id", suffix))));

    // Logged here rather than at the call site so that a run which fails partway still reports
    // what the earlier run observed.
    LOG(INFO) << CURRENT_TEST_NAME() << " | " << suffix << ": fastpath writes "
              << result.fastpath_writes;
    for (const auto& [id, seen] : result.probes) {
      LOG(INFO) << CURRENT_TEST_NAME() << " | " << suffix << ": probe for row " << id << " saw "
                << seen << " row(s)";
    }
    return result;
  }
};

// An autonomous DDL reached from inside a transaction block is not top level, so it does not take
// the optimization and writes its rows to the intents db as usual. The two tests below reach that
// state by the two different routes YbGetSkipIntentsOptimizationInfo recognises.
TEST_F(SkipIntentsAutonomousDdlTest, CtasInTxnBlockSkipsOptimization) {
  auto conn = ASSERT_RESULT(Connect());

  auto writes_before = ASSERT_RESULT(GetSkipIntentsCount());

  // Inside an explicit transaction block IsTransactionBlock() is true, so the CTAS is not
  // top level.
  ASSERT_OK(conn.Execute("BEGIN"));
  ASSERT_OK(conn.Execute(
      "CREATE TABLE autonomous_txn_ctas AS SELECT g AS id FROM generate_series(1, 100) g"));
  auto writes_after = ASSERT_RESULT(GetSkipIntentsCount());
  ASSERT_OK(conn.Execute("COMMIT"));

  ASSERT_NO_FATALS(
      VerifyCtasBypassedFastpath(&conn, "autonomous_txn_ctas", writes_before, writes_after));
}

TEST_F(SkipIntentsAutonomousDdlTest, CtasInTriggerSkipsOptimization) {
  auto conn = ASSERT_RESULT(Connect());

  ASSERT_OK(conn.Execute("CREATE TABLE autonomous_trig_src (id INT PRIMARY KEY)"));
  ASSERT_OK(conn.Execute(
      "CREATE OR REPLACE FUNCTION autonomous_trig_func() RETURNS TRIGGER AS $$\n"
      "BEGIN\n"
      "  CREATE TABLE autonomous_trig_ctas AS SELECT g AS id FROM generate_series(1, 100) g;\n"
      "  RETURN NEW;\n"
      "END; $$ LANGUAGE plpgsql;"));
  ASSERT_OK(conn.Execute(
      "CREATE TRIGGER autonomous_trig AFTER INSERT ON autonomous_trig_src\n"
      "FOR EACH ROW EXECUTE PROCEDURE autonomous_trig_func();"));

  auto writes_before = ASSERT_RESULT(GetSkipIntentsCount());

  // Reaches the CTAS with YbGetTriggerDepth() > 0, so it is not top level. This variant does not
  // depend on DDL being permitted inside an explicit transaction block.
  ASSERT_OK(conn.Execute("INSERT INTO autonomous_trig_src VALUES (1)"));
  auto writes_after = ASSERT_RESULT(GetSkipIntentsCount());

  ASSERT_NO_FATALS(
      VerifyCtasBypassedFastpath(&conn, "autonomous_trig_ctas", writes_before, writes_after));
}

/*
 * Consider the case of an autonomous DDL where the skip intents optimization is used
 * initially and then turns off part-way through the DDL. The reads after the optimization is
 * turned off would still have to read with a time set to the in_txn_limit to see the rows
 * that were written directly to regular DB. However, for autonomous DDLs, no in_txn_limit
 * exists. So, "Now()" is picked as the read time in such cases instead of leaving it at the
 * transaction snapshot for the DDL which would miss reading the regular DB rows.
 *
 * The below test will fail if "Now()" is not picked when in_txn_limit doesn't exist for a
 * transaction (e.g., autonomous DDL). The test uses a PL/pgSQL EXCEPTION block that will
 * turn-off the optimization part-way in the DDL.
 *
 * Rather than hard-code what the probes should see, the same statement is run twice and compared.
 * With the optimization off every row goes to the intents db, so that run is by definition the
 * answer the optimization has to preserve -- including any YugabyteDB deviation from PostgreSQL
 * around in_txn_limit (GHI #10142), which is not what this test is about.
 *
 * Picking "Now()" rather than clearing the read time matters as well. Clearing would leave the
 * tserver to pick one and report it back through used_read_time, which
 * YBTransaction::Impl::Flushed DFATALs on before overwriting the read point of the whole
 * transaction -- fatal in a debug build. The two tests above reach the same fallback and are what
 * catch that: to confirm all three still cover it, make AsyncRpcBase clear the read time on that
 * path and watch them fail.
 */
TEST_F(SkipIntentsAutonomousDdlTest, CtasSeesSameRowsAfterMidStatementFlip) {
  const auto baseline =
      ASSERT_RESULT(RunMidStatementFlipScenario("base", /* fastpath_enabled = */ false));
  const auto optimized =
      ASSERT_RESULT(RunMidStatementFlipScenario("opt", /* fastpath_enabled = */ true));

  // Both premises. Without them the two runs took the same path and the comparison proves nothing.
  ASSERT_EQ(baseline.fastpath_writes, 0)
      << "The baseline run must not use the write fastpath at all";
  ASSERT_GT(optimized.fastpath_writes, 0)
      << "The optimized run must start on the write fastpath before the subtransaction flips it";
  ASSERT_EQ(baseline.probes.size(), 3);

  ASSERT_EQ(optimized.probes, baseline.probes)
      << "The optimization changed what a read of the new relation sees. Rows written to the "
      << "regular db before the optimization was disabled are missing from the reads after it.";
}

class SkipIntentsPITRTest : public SkipIntentsMetricTest {
 protected:
  void SetUp() override {
    SkipIntentsMetricTest::SetUp();
    client_ = ASSERT_RESULT(cluster_->CreateClient());
    snapshot_util_.SetProxy(&client_->proxy_cache());
    snapshot_util_.SetCluster(cluster_.get());
  }

  void DoTestPITRAfterSkipIntentsWrites(bool use_txn_block) {
    auto conn = ASSERT_RESULT(Connect());
    const std::string kDbName = "yugabyte";

    if (use_txn_block) {
      ASSERT_OK(conn.Execute("SET default_transaction_isolation TO 'READ COMMITTED'"));
      // Pre-existing table to verify restore doesn't break it.
      ASSERT_OK(conn.Execute("CREATE TABLE preexisting (id INT PRIMARY KEY)"));
      ASSERT_OK(conn.Execute(
          "INSERT INTO preexisting SELECT g FROM generate_series(1, 100) g"));
    } else {
      // Create a source table to SELECT from during CTAS.
      ASSERT_OK(conn.Execute("CREATE TABLE preexisting AS SELECT generate_series(1, 500) AS id"));
    }

    // Set up a snapshot schedule on this database.
    const int kSnapshotIntervalSecs = 1;
    auto schedule_id = ASSERT_RESULT(snapshot_util_.CreateSchedule(
        kDbName, client::WaitSnapshot::kTrue,
        MonoDelta::FromSeconds(kSnapshotIntervalSecs)));

    // Capture the restore time BEFORE the writes.
    Timestamp current_time(ASSERT_RESULT(WallClock()->Now()).time_point);
    HybridTime restore_time = HybridTime::FromMicros(current_time.ToInt64());

    // Wait for a snapshot to cover the restore time.
    SleepFor(kSnapshotIntervalSecs * 5s);

    auto writes_before = ASSERT_RESULT(GetSkipIntentsCount());

    if (use_txn_block) {
      ASSERT_OK(conn.Execute("BEGIN"));
      ASSERT_OK(conn.Execute("CREATE TABLE pitr_test (id INT PRIMARY KEY)"));
      ASSERT_OK(conn.Execute(
          "INSERT INTO pitr_test SELECT g FROM generate_series(1, 200) g"));
      ASSERT_OK(conn.Execute("COMMIT"));
    } else {
      ASSERT_OK(conn.Execute("CREATE TABLE pitr_test AS SELECT * FROM preexisting"));
    }

    auto writes_after = ASSERT_RESULT(GetSkipIntentsCount());

    LOG(INFO) << "Skip-intents writes: " << writes_before << " -> " << writes_after;
    ASSERT_GT(writes_after, writes_before)
        << "Should have used skip-intents (data written directly to regular DB)";

    // Verify the table exists and has data before restore.
    auto count = ASSERT_RESULT(conn.FetchRow<PGUint64>("SELECT count(*) FROM pitr_test"));
    if (use_txn_block) {
      ASSERT_EQ(count, 200);
    } else {
      ASSERT_EQ(count, 500);
    }

    // Restore to the time before the writes.
    LOG(INFO) << "Restoring to " << restore_time;
    auto snapshot_id = ASSERT_RESULT(
        snapshot_util_.PickSuitableSnapshot(schedule_id, restore_time));
    ASSERT_OK(snapshot_util_.RestoreSnapshot(snapshot_id, restore_time));
    LOG(INFO) << "Restoration complete";

    // After restore, the created table should not exist in PG catalog.
    // The DocDB table (which received skip-intents writes to regular DB) should
    // be cleaned up because PG catalog no longer references it.
    client::VerifyTableNotExists(client_.get(), kDbName, "pitr_test", 30);

    // Verify via SQL that the table is not accessible.
    conn = ASSERT_RESULT(Connect());
    auto result = conn.Execute("SELECT count(*) FROM pitr_test");
    ASSERT_NOK(result) << "Table pitr_test should not exist after PITR restore";

    // Pre-existing table and its data should be intact.
    auto preexisting_count = ASSERT_RESULT(
        conn.FetchRow<PGUint64>("SELECT count(*) FROM preexisting"));
    if (use_txn_block) {
      ASSERT_EQ(preexisting_count, 100);
    } else {
      ASSERT_EQ(preexisting_count, 500);
    }
  }

  client::SnapshotTestUtil snapshot_util_;
  std::unique_ptr<client::YBClient> client_;
};

// Verify that PITR correctly handles tables whose data was written via the
// skip-intents optimization (directly to regular DB, bypassing the intents
// layer).  After restoring to a point before the CTAS, the table and its data
// should be gone.
TEST_F(SkipIntentsPITRTest, TestPITRAfterSkipIntentsCTAS) {
  DoTestPITRAfterSkipIntentsWrites(/* use_txn_block = */ false);
}

// Same as above but with a transaction block: BEGIN, CREATE TABLE, INSERT,
// COMMIT - then restore to before the transaction.
TEST_F(SkipIntentsPITRTest, TestPITRAfterSkipIntentsTxnBlock) {
  DoTestPITRAfterSkipIntentsWrites(/* use_txn_block = */ true);
}

TEST_F(SkipIntentsPITRTest, TestPITRBeforeCommitForTxnBlock) {
  auto conn = ASSERT_RESULT(Connect());
  const std::string kDbName = "yugabyte";

  ASSERT_OK(conn.Execute("SET default_transaction_isolation TO 'READ COMMITTED'"));

  // Set up a snapshot schedule.
  const int kSnapshotIntervalSecs = 1;
  auto schedule_id = ASSERT_RESULT(snapshot_util_.CreateSchedule(
      kDbName, client::WaitSnapshot::kTrue,
      MonoDelta::FromSeconds(kSnapshotIntervalSecs)));

  ASSERT_OK(conn.Execute("BEGIN"));
  ASSERT_OK(conn.Execute("CREATE TABLE txn_pitr_uncommitted (id INT PRIMARY KEY)"));
  ASSERT_OK(conn.Execute(
      "INSERT INTO txn_pitr_uncommitted SELECT g FROM generate_series(1, 100) g"));

  // Capture restore time BEFORE the commit
  Timestamp current_time(ASSERT_RESULT(WallClock()->Now()).time_point);
  HybridTime restore_time = HybridTime::FromMicros(current_time.ToInt64());

  // Wait for a snapshot.
  SleepFor(kSnapshotIntervalSecs * 5s);

  ASSERT_OK(conn.Execute("COMMIT"));

  // Verify data exists before restore.
  auto count = ASSERT_RESULT(
      conn.FetchRow<PGUint64>("SELECT count(*) FROM txn_pitr_uncommitted"));
  ASSERT_EQ(count, 100);

  // Restore to before the commit.
  LOG(INFO) << "Restoring to " << restore_time;
  auto snapshot_id = ASSERT_RESULT(
      snapshot_util_.PickSuitableSnapshot(schedule_id, restore_time));
  ASSERT_OK(snapshot_util_.RestoreSnapshot(snapshot_id, restore_time));
  LOG(INFO) << "Restoration complete";

  // The transaction-created table should not exist.
  // The tablet might have been created and written to (since skip-intents writes directly
  // to regular DB), but since the catalog transaction was uncommitted at restore_time,
  // the table will be gone from the catalog, and the orphan tablet will eventually be
  // cleaned up by the master's catalog manager.
  client::VerifyTableNotExists(client_.get(), kDbName, "txn_pitr_uncommitted", 30);

  conn = ASSERT_RESULT(Connect());
  auto result = conn.Execute("SELECT count(*) FROM txn_pitr_uncommitted");
  ASSERT_NOK(result) << "Table txn_pitr_uncommitted should not exist after PITR restore";
}

TEST_F(SkipIntentsMetricTest, ConcurrentPublicationCTAS) {
  auto conn = ASSERT_RESULT(Connect());

  std::atomic<bool> stop_publication_thread{false};
  std::thread pub_thread([this, &stop_publication_thread]() {
    auto bg_conn = ASSERT_RESULT(Connect());
    while (!stop_publication_thread.load(std::memory_order_acquire)) {
      WARN_NOT_OK(bg_conn.Execute("CREATE PUBLICATION test_pub FOR ALL TABLES"),
                  "Failed to create publication");
      WARN_NOT_OK(bg_conn.Execute("DROP PUBLICATION test_pub"),
                  "Failed to drop publication");
    }
  });

  for (int i = 0; i < 20; ++i) {
    auto s = conn.ExecuteFormat("CREATE TABLE ctas_test_$0 AS SELECT generate_series(1, 10) id", i);
    if (!s.ok()) {
      // DDL operations can fail with a restart read error if another DDL (e.g. our concurrent
      // CREATE/DROP PUBLICATION) increments the catalog version. Simply retry in this test.
      if (s.ToString().find("Catalog Version Mismatch") != std::string::npos ||
          s.ToString().find("Restart read required") != std::string::npos ||
          s.ToString().find("could not serialize access due to concurrent update") !=
              std::string::npos) {
        --i; // Retry the same iteration
        continue;
      }
      ASSERT_OK(s);
    }
  }

  stop_publication_thread.store(true, std::memory_order_release);
  pub_thread.join();
}

TEST_F(SkipIntentsMetricTest, TestGucCannotBeChangedInImplicitTxn) {
  auto conn = ASSERT_RESULT(Connect());

  auto result = conn.Execute(
      "DO $$ BEGIN\n"
      "  CREATE TABLE implicit_txn_guc_test AS SELECT 1 AS id;\n"
      "  SET yb_enable_new_relation_fastpath_write_in_txn_blocks = on;\n"
      "END $$;");

  ASSERT_NOK(result);
  ASSERT_STR_CONTAINS(
      result.ToString(),
      "cannot be changed after any query has been run in the transaction");
}

TEST_F(SkipIntentsMetricTest, TestGucCanBeChangedByNormalUser) {
  auto conn = ASSERT_RESULT(Connect());

  ASSERT_OK(conn.Execute("CREATE USER normal_user"));
  ASSERT_OK(conn.Execute("SET ROLE normal_user"));

  ASSERT_OK(conn.Execute("SET yb_enable_new_relation_fastpath_write = on"));
  ASSERT_OK(conn.Execute("SET yb_enable_new_relation_fastpath_write_in_txn_blocks = on"));

  auto val1 = ASSERT_RESULT(conn.FetchRow<std::string>(
      "SHOW yb_enable_new_relation_fastpath_write"));
  ASSERT_EQ(val1, "on");

  auto val2 = ASSERT_RESULT(conn.FetchRow<std::string>(
      "SHOW yb_enable_new_relation_fastpath_write_in_txn_blocks"));
  ASSERT_EQ(val2, "on");

  // Now test turning them off
  ASSERT_OK(conn.Execute("SET yb_enable_new_relation_fastpath_write_in_txn_blocks = off"));
  ASSERT_OK(conn.Execute("SET yb_enable_new_relation_fastpath_write = off"));

  auto val3 = ASSERT_RESULT(conn.FetchRow<std::string>(
      "SHOW yb_enable_new_relation_fastpath_write"));
  ASSERT_EQ(val3, "off");

  auto val4 = ASSERT_RESULT(conn.FetchRow<std::string>(
      "SHOW yb_enable_new_relation_fastpath_write_in_txn_blocks"));
  ASSERT_EQ(val4, "off");
}

// The GUCs can be set per role, per database and in connection options, not only with SET. The
// validation pass of ALTER ROLE/DATABASE ... SET runs inside the ALTER's transaction, and
// per-role, per-database and connection option values are applied during backend startup after a
// snapshot has been taken, so a check that refuses any change once a snapshot exists makes ALTER
// fail, drops a per-role or per-database value with a WARNING, and refuses a connection that sets
// one of the GUCs in its options.
TEST_F(SkipIntentsMetricTest, TestGucSetThroughRoleDatabaseAndConnectionOptions) {
  constexpr auto kParentGuc = "yb_enable_new_relation_fastpath_write";
  constexpr auto kInTxnBlocksGuc = "yb_enable_new_relation_fastpath_write_in_txn_blocks";
  auto conn = ASSERT_RESULT(Connect());
  ASSERT_OK(conn.Execute("CREATE ROLE fastpath_role LOGIN"));
  ASSERT_OK(conn.Execute("CREATE DATABASE fastpath_db"));

  ASSERT_OK(conn.ExecuteFormat("ALTER ROLE fastpath_role SET $0 = off", kInTxnBlocksGuc));
  ASSERT_OK(conn.ExecuteFormat("ALTER DATABASE fastpath_db SET $0 = off", kParentGuc));
  {
    auto role_conn = ASSERT_RESULT(ConnectToDBAsUser("yugabyte", "fastpath_role"));
    ASSERT_EQ(ASSERT_RESULT(role_conn.FetchRow<std::string>(
        Format("SHOW $0", kInTxnBlocksGuc))), "off");
    auto db_conn = ASSERT_RESULT(ConnectToDB("fastpath_db"));
    ASSERT_EQ(ASSERT_RESULT(db_conn.FetchRow<std::string>(Format("SHOW $0", kParentGuc))), "off");
  }

  // yb_enable_new_relation_fastpath_write being off in the session running ALTER ROLE says
  // nothing about its value in the role's sessions.
  ASSERT_OK(conn.ExecuteFormat("SET $0 = off", kParentGuc));
  ASSERT_OK(conn.ExecuteFormat("ALTER ROLE fastpath_role SET $0 = on", kInTxnBlocksGuc));
  {
    auto role_conn = ASSERT_RESULT(ConnectToDBAsUser("yugabyte", "fastpath_role"));
    ASSERT_EQ(ASSERT_RESULT(role_conn.FetchRow<std::string>(Format("SHOW $0", kParentGuc))), "on");
    ASSERT_EQ(ASSERT_RESULT(role_conn.FetchRow<std::string>(
        Format("SHOW $0", kInTxnBlocksGuc))), "on");
  }

  {
    auto options_conn = ASSERT_RESULT(ConnectUsingString(Format(
        "host=$0 port=$1 user=$2 options='-c $3=off -c $4=off'",
        pg_ts->bind_host(), pg_ts->ysql_port(), PGConnSettings::kDefaultUser, kInTxnBlocksGuc,
        kParentGuc)));
    ASSERT_EQ(ASSERT_RESULT(options_conn.FetchRow<std::string>(
        Format("SHOW $0", kParentGuc))), "off");
    ASSERT_EQ(ASSERT_RESULT(options_conn.FetchRow<std::string>(
        Format("SHOW $0", kInTxnBlocksGuc))), "off");
  }

  // SET keeps the transaction-state restriction.
  ASSERT_OK(conn.Execute("BEGIN"));
  ASSERT_RESULT(conn.FetchRow<int32_t>("SELECT 1"));
  auto status = conn.ExecuteFormat("SET $0 = on", kParentGuc);
  ASSERT_NOK(status);
  ASSERT_STR_CONTAINS(status.ToString(), "cannot be changed after any query has been run");
  ASSERT_OK(conn.Execute("ROLLBACK"));
  // SET ... TO DEFAULT, like RESET, assigns the reset value without the check hook.
  ASSERT_OK(conn.Execute("BEGIN"));
  ASSERT_RESULT(conn.FetchRow<int32_t>("SELECT 1"));
  ASSERT_OK(conn.ExecuteFormat("SET $0 TO DEFAULT", kParentGuc));
  ASSERT_OK(conn.Execute("ROLLBACK"));
}

// RESET assigns a GUC its reset value without calling the check hook, so it can change
// yb_enable_new_relation_fastpath_write inside a transaction block. The transaction must keep the
// value it had when it first used the optimization, here at the CREATE TABLE. A per-role setting
// makes the reset value off, and RESET turns the optimization off after a write has skipped the
// intents db.
TEST_F(SkipIntentsMetricTest, TestGucResetToOffInsideTxnBlock) {
  constexpr auto kParentGuc = "yb_enable_new_relation_fastpath_write";
  auto conn = ASSERT_RESULT(Connect());
  ASSERT_OK(conn.Execute("CREATE ROLE reset_role LOGIN"));
  ASSERT_OK(conn.Execute("GRANT CREATE ON SCHEMA public TO reset_role"));
  ASSERT_OK(conn.ExecuteFormat("ALTER ROLE reset_role SET $0 = off", kParentGuc));

  auto role_conn = ASSERT_RESULT(ConnectToDBAsUser("yugabyte", "reset_role"));
  ASSERT_OK(role_conn.ExecuteFormat("SET $0 = on", kParentGuc));
  ASSERT_OK(role_conn.Execute("BEGIN"));
  ASSERT_OK(role_conn.Execute("CREATE TABLE reset_to_off (k INT PRIMARY KEY, v INT)"));
  const auto writes_before = ASSERT_RESULT(GetSkipIntentsCount());
  ASSERT_OK(role_conn.Execute(
      "INSERT INTO reset_to_off SELECT g, g FROM generate_series(1, 10) g"));
  ASSERT_GT(ASSERT_RESULT(GetSkipIntentsCount()), writes_before)
      << "The insert must skip the intents db for the test to cover anything";
  ASSERT_OK(role_conn.ExecuteFormat("RESET $0", kParentGuc));
  ASSERT_EQ(ASSERT_RESULT(role_conn.FetchRow<std::string>(Format("SHOW $0", kParentGuc))), "off");
  ASSERT_EQ(ASSERT_RESULT(role_conn.FetchRow<int64_t>("SELECT count(*) FROM reset_to_off")), 10)
      << "A read after the RESET missed the rows written to the regular db";
  ASSERT_OK(role_conn.Execute("COMMIT"));
  ASSERT_EQ(ASSERT_RESULT(role_conn.FetchRow<int64_t>("SELECT count(*) FROM reset_to_off")), 10);
}

// The other direction: the reset value is the default, on, and RESET turns the optimization on
// after writes have gone to the intents db.
TEST_F(SkipIntentsMetricTest, TestGucResetToOnInsideTxnBlock) {
  constexpr auto kParentGuc = "yb_enable_new_relation_fastpath_write";
  auto conn = ASSERT_RESULT(Connect());
  ASSERT_OK(conn.ExecuteFormat("SET $0 = off", kParentGuc));
  ASSERT_OK(conn.Execute("BEGIN"));
  ASSERT_OK(conn.Execute("CREATE TABLE reset_to_on (k INT PRIMARY KEY, v INT)"));
  ASSERT_OK(conn.Execute("INSERT INTO reset_to_on SELECT g, g FROM generate_series(1, 10) g"));
  ASSERT_OK(conn.ExecuteFormat("RESET $0", kParentGuc));
  ASSERT_EQ(ASSERT_RESULT(conn.FetchRow<std::string>(Format("SHOW $0", kParentGuc))), "on");
  const auto writes_before = ASSERT_RESULT(GetSkipIntentsCount());
  ASSERT_OK(conn.Execute("UPDATE reset_to_on SET v = v + 100"));
  ASSERT_OK(conn.Execute("INSERT INTO reset_to_on SELECT g, g FROM generate_series(11, 20) g"));
  const auto writes_after = ASSERT_RESULT(GetSkipIntentsCount());
  ASSERT_OK(conn.Execute("COMMIT"));
  // Checked before the write count so that a run without the fix also reports what it did to the
  // data.
  ASSERT_EQ(ASSERT_RESULT(conn.FetchRow<int64_t>("SELECT count(*) FROM reset_to_on")), 20);
  ASSERT_EQ(ASSERT_RESULT(conn.FetchRow<int64_t>(
      "SELECT count(*) FROM reset_to_on WHERE k <= 10 AND v = k + 100")), 10)
      << "Rows written to the intents db before the RESET overtook the updates made after it";
  ASSERT_EQ(writes_after, writes_before)
      << "A transaction that first used the optimization with it off must not skip the intents db";
}

// In an extended-protocol pipeline, statements before the Sync share one transaction that is not a
// transaction block, and SET takes no snapshot, so the check hook accepts a SET there. The value
// must then apply to the rest of that transaction, so the transaction may not fix the GUC values
// before it first uses the optimization.
TEST_F(SkipIntentsMetricTest, TestGucSetEarlierInPipeline) {
  // PQconnectdb does not retry, so wait for the server to accept connections first.
  ASSERT_RESULT(Connect());
  const auto conn_str = Format(
      "host=$0 port=$1 user=$2", pg_ts->bind_host(), pg_ts->ysql_port(),
      PGConnSettings::kDefaultUser);
  PGConnPtr conn(PQconnectdb(conn_str.c_str()));
  ASSERT_EQ(PQstatus(conn.get()), CONNECTION_OK) << PQerrorMessage(conn.get());

  auto run_pipeline = [&conn](const std::vector<std::string>& queries) -> Status {
    SCHECK_EQ(PQenterPipelineMode(conn.get()), 1, IllegalState, PQerrorMessage(conn.get()));
    for (const auto& query : queries) {
      SCHECK_EQ(PQsendQueryParams(conn.get(), query.c_str(), 0, nullptr, nullptr, nullptr,
                                  nullptr, 0),
                1, IllegalState, PQerrorMessage(conn.get()));
    }
    SCHECK_EQ(PQpipelineSync(conn.get()), 1, IllegalState, PQerrorMessage(conn.get()));
    // A NULL result only separates one command's results from the next; read on to the sync.
    for (;;) {
      PGResultPtr res(PQgetResult(conn.get()));
      if (!res) {
        SCHECK_NE(PQstatus(conn.get()), CONNECTION_BAD, IllegalState, PQerrorMessage(conn.get()));
        continue;
      }
      const auto status = PQresultStatus(res.get());
      if (status == PGRES_PIPELINE_SYNC) {
        break;
      }
      SCHECK(status == PGRES_COMMAND_OK || status == PGRES_TUPLES_OK, IllegalState,
             PQresultErrorMessage(res.get()));
    }
    SCHECK_EQ(PQexitPipelineMode(conn.get()), 1, IllegalState, PQerrorMessage(conn.get()));
    return Status::OK();
  };

  // Premise: the same statement in a pipeline takes the fastpath when the GUC is left on.
  auto writes_before = ASSERT_RESULT(GetSkipIntentsCount());
  ASSERT_OK(run_pipeline(
      {"CREATE TABLE pipeline_on AS SELECT g AS k FROM generate_series(1, 100) g"}));
  ASSERT_GT(ASSERT_RESULT(GetSkipIntentsCount()), writes_before)
      << "The CTAS must take the fastpath for the test to cover anything";

  writes_before = ASSERT_RESULT(GetSkipIntentsCount());
  ASSERT_OK(run_pipeline({
      "SET yb_enable_new_relation_fastpath_write = off",
      "CREATE TABLE pipeline_off AS SELECT g AS k FROM generate_series(1, 100) g"}));
  ASSERT_EQ(ASSERT_RESULT(GetSkipIntentsCount()), writes_before)
      << "The CTAS ignored the SET earlier in its pipeline";
}

// A SET inside a transaction block, before the transaction's first query, applies to that
// transaction. A multi-statement query runs in an implicit transaction block, so the check hook
// must accept a SET there too.
TEST_F(SkipIntentsMetricTest, TestGucSetInsideTxnBlockBeforeFirstQuery) {
  constexpr auto kParentGuc = "yb_enable_new_relation_fastpath_write";
  auto conn = ASSERT_RESULT(Connect());
  ASSERT_OK(conn.ExecuteFormat("SET $0 = off; SET search_path = public", kParentGuc));
  ASSERT_EQ(ASSERT_RESULT(conn.FetchRow<std::string>(Format("SHOW $0", kParentGuc))), "off");
  ASSERT_OK(conn.ExecuteFormat("SET $0 = on; SET search_path = public", kParentGuc));
  ASSERT_EQ(ASSERT_RESULT(conn.FetchRow<std::string>(Format("SHOW $0", kParentGuc))), "on");

  // Premise: the same statement in a transaction block takes the fastpath when the GUC is left on.
  auto writes_before = ASSERT_RESULT(GetSkipIntentsCount());
  ASSERT_OK(conn.Execute("BEGIN"));
  ASSERT_OK(conn.Execute("CREATE TABLE block_on AS SELECT g AS k FROM generate_series(1, 100) g"));
  ASSERT_OK(conn.Execute("COMMIT"));
  ASSERT_GT(ASSERT_RESULT(GetSkipIntentsCount()), writes_before)
      << "The CTAS must take the fastpath for the test to cover anything";

  writes_before = ASSERT_RESULT(GetSkipIntentsCount());
  ASSERT_OK(conn.Execute("BEGIN"));
  ASSERT_OK(conn.ExecuteFormat("SET $0 = off", kParentGuc));
  ASSERT_OK(conn.Execute("CREATE TABLE block_off AS SELECT g AS k FROM generate_series(1, 100) g"));
  ASSERT_OK(conn.Execute("COMMIT"));
  ASSERT_EQ(ASSERT_RESULT(GetSkipIntentsCount()), writes_before)
      << "The CTAS ignored the SET earlier in its transaction block";
}

// A configuration file reload must not be lost when it reaches a session that is idle in a
// transaction block: it is applied once and never retried. Runtime PG flags such as the kill switch
// ysql_yb_enable_new_relation_fastpath_write are delivered this way.
TEST_F(SkipIntentsMetricTest, TestConfigReloadInsideTxnBlock) {
  constexpr auto kParentGuc = "yb_enable_new_relation_fastpath_write";
  auto conn = ASSERT_RESULT(Connect());
  auto observer = ASSERT_RESULT(Connect());
  ASSERT_OK(conn.Execute("BEGIN"));
  ASSERT_RESULT(conn.FetchRow<int32_t>("SELECT 1"));

  ASSERT_OK(cluster_->SetFlagOnTServers("ysql_yb_enable_new_relation_fastpath_write", "false"));
  // The flag reaches a backend as a SIGHUP that it applies before running its next command. Wait
  // for another backend on this tserver to have applied it, which means the signal was delivered.
  ASSERT_OK(LoggedWaitFor(
      [&observer]() -> Result<bool> {
        return VERIFY_RESULT(observer.FetchRow<std::string>(
                   "SHOW yb_enable_new_relation_fastpath_write")) == "off";
      },
      MonoDelta::FromSeconds(kTimeMultiplier * 60), "the reload to reach the backends"));

  ASSERT_EQ(ASSERT_RESULT(conn.FetchRow<std::string>(Format("SHOW $0", kParentGuc))), "off");
  ASSERT_OK(conn.Execute("COMMIT"));
  ASSERT_EQ(ASSERT_RESULT(conn.FetchRow<std::string>(Format("SHOW $0", kParentGuc))), "off")
      << "The reload that arrived inside the transaction block was lost";
}

// A function's SET clause is applied inside the calling statement, where the GUCs cannot change,
// so CREATE/ALTER FUNCTION must refuse it rather than leave a function that cannot be called. The
// value is validated with the same source as ALTER ROLE ... SET, which the check hooks accept, and
// only CREATE FUNCTION with check_function_bodies on also applies the clause while validating.
TEST_F(SkipIntentsMetricTest, TestGucRejectedInFunctionSetClause) {
  constexpr auto kError = "cannot be set in a function's SET clause";
  auto conn = ASSERT_RESULT(Connect());
  ASSERT_OK(conn.Execute("CREATE FUNCTION fastpath_f() RETURNS INT AS 'SELECT 1' LANGUAGE sql"));

  for (const auto* guc : {"yb_enable_new_relation_fastpath_write",
                          "yb_enable_new_relation_fastpath_write_in_txn_blocks"}) {
    SCOPED_TRACE(guc);
    for (const auto* clause : {"= off", "FROM CURRENT"}) {
      SCOPED_TRACE(clause);
      auto status = conn.ExecuteFormat("ALTER FUNCTION fastpath_f() SET $0 $1", guc, clause);
      ASSERT_NOK(status);
      ASSERT_STR_CONTAINS(status.ToString(), kError);
    }
    // check_function_bodies = off, as in a dump restore, skips the run of the function's SET
    // clause that would otherwise reject it at CREATE time.
    for (const auto* check_function_bodies : {"on", "off"}) {
      SCOPED_TRACE(Format("check_function_bodies = $0", check_function_bodies));
      ASSERT_OK(conn.ExecuteFormat("SET check_function_bodies = $0", check_function_bodies));
      auto status = conn.ExecuteFormat(
          "CREATE FUNCTION fastpath_g() RETURNS INT AS 'SELECT 1' LANGUAGE sql SET $0 = off", guc);
      ASSERT_NOK(status);
      ASSERT_STR_CONTAINS(status.ToString(), kError);
    }
    ASSERT_OK(conn.ExecuteFormat("ALTER FUNCTION fastpath_f() RESET $0", guc));
  }
  ASSERT_EQ(ASSERT_RESULT(conn.FetchRow<int32_t>("SELECT fastpath_f()")), 1);
}

// Startup must not depend on where the GUC and yb_ddl_transaction_block_enabled land in
// ysql_pg.conf. Settings from --ysql_pg_conf_csv are written ahead of the block that
// AppendPgGFlags generates from the PG gflags, so the GUC here is assigned while
// yb_ddl_transaction_block_enabled still holds its compiled-in default rather than the value the
// cluster runs with. That default is false in debug builds, where the dependency check used to
// reject this configuration and the postmaster refused to start even though the cluster does run
// with transactional DDL on. Release builds compile the default to true, which masks the
// ordering, so this test only bites in debug.
class SkipIntentsGucConfOrderingTest : public SkipIntentsMetricTest {
 protected:
  void UpdateMiniClusterOptions(ExternalMiniClusterOptions* options) override {
    SkipIntentsMetricTest::UpdateMiniClusterOptions(options);
    // Set the GUC through ysql_pg_conf_csv, and drop the gflag the base class sets so that
    // AppendPgGFlags leaves it at its default: postgres applies only the last occurrence of a
    // parameter in the file, so a gflag line would re-assign the GUC after
    // yb_ddl_transaction_block_enabled and hide the ordering.
    std::erase_if(options->extra_tserver_flags, [](const std::string& flag) {
      return flag.starts_with("--ysql_yb_enable_new_relation_fastpath_write_in_txn_blocks=");
    });
    options->extra_tserver_flags.emplace_back(
        "--ysql_pg_conf_csv=yb_enable_new_relation_fastpath_write_in_txn_blocks=true");
  }
};

TEST_F(SkipIntentsGucConfOrderingTest, TestGucSetBeforeDdlTransactionBlock) {
  auto conn = ASSERT_RESULT(Connect());

  ASSERT_EQ(
      ASSERT_RESULT(conn.FetchRow<std::string>("SHOW yb_ddl_transaction_block_enabled")), "on");
  ASSERT_EQ(
      ASSERT_RESULT(conn.FetchRow<std::string>(
          "SHOW yb_enable_new_relation_fastpath_write_in_txn_blocks")),
      "on");
}

// A statement that cannot be retried for a reason of its own reports that reason even when the
// transaction has already taken the write fastpath. This mirrors the second permutation of the
// yb.orig.inplace_catalog_updates isolation test: the GRANT updates pg_class first, so the CREATE
// INDEX in the other transaction fails on its own inplace catalog update, after its backfill has
// already skipped intents. The two DDL transactions have to run concurrently, which the fixture's
// new DDL mode provides: without concurrent DDL the CREATE INDEX fails on a plain sys_catalog
// write conflict that never reaches the query layer retry logic, carrying no reason at all.
TEST_F(SkipIntentsMetricTest, TestRetryReasonPrefersStatementOverSkippedIntents) {
  auto setup_conn = ASSERT_RESULT(Connect());
  ASSERT_OK(setup_conn.Execute("CREATE TABLE retry_reason_tb (k INT, v INT)"));
  ASSERT_OK(setup_conn.Execute(
      "INSERT INTO retry_reason_tb SELECT i, i FROM generate_series(1, 10) AS i"));
  ASSERT_OK(setup_conn.Execute("CREATE ROLE retry_reason_role"));

  auto grant_conn = ASSERT_RESULT(Connect());
  auto index_conn = ASSERT_RESULT(Connect());
  ASSERT_OK(grant_conn.Execute("BEGIN TRANSACTION ISOLATION LEVEL REPEATABLE READ"));
  ASSERT_OK(index_conn.Execute("BEGIN TRANSACTION ISOLATION LEVEL REPEATABLE READ"));
  ASSERT_OK(grant_conn.Execute("GRANT DELETE ON TABLE retry_reason_tb TO retry_reason_role"));

  // TODO(#38494): the build of an index on a table that existed before the transaction no longer
  // takes the fastpath, so the skipped-intents state is not set here and its lower precedence is
  // not exercised. No other statement was found that skips intents before it conflicts.
  auto result = index_conn.Execute(
      "CREATE INDEX NONCONCURRENTLY retry_reason_idx ON retry_reason_tb(v)");
  ASSERT_NOK(result);
  ASSERT_STR_CONTAINS(result.ToString(), "could not serialize access due to concurrent update");
  ASSERT_STR_CONTAINS(result.ToString(), "retry of CREATE INDEX has not been validated");
}

// ysql_yb_enable_new_relation_fastpath_write is the kill switch for the optimization as a whole,
// so turning it off has to be enough on its own: the cluster comes up with
// ysql_yb_enable_new_relation_fastpath_write_in_txn_blocks left on, and nothing takes the
// fastpath.
class SkipIntentsFastpathDisabledTest : public SkipIntentsMetricTest {
 protected:
  void UpdateMiniClusterOptions(ExternalMiniClusterOptions* options) override {
    SkipIntentsMetricTest::UpdateMiniClusterOptions(options);
    options->extra_tserver_flags.emplace_back(
        "--ysql_yb_enable_new_relation_fastpath_write=false");
  }
};

TEST_F(SkipIntentsFastpathDisabledTest, TestKillSwitchDisablesFastpath) {
  auto conn = ASSERT_RESULT(Connect());

  ASSERT_EQ(
      ASSERT_RESULT(conn.FetchRow<std::string>("SHOW yb_enable_new_relation_fastpath_write")),
      "off");
  ASSERT_EQ(
      ASSERT_RESULT(conn.FetchRow<std::string>(
          "SHOW yb_enable_new_relation_fastpath_write_in_txn_blocks")),
      "on");

  // The parent gates the optimization, so no write takes the fastpath whatever this GUC says.
  auto initial_writes = ASSERT_RESULT(GetSkipIntentsCount());
  ASSERT_OK(conn.Execute("CREATE TABLE parent_off_tb AS SELECT generate_series(1, 100) AS id"));
  ASSERT_EQ(ASSERT_RESULT(GetSkipIntentsCount()), initial_writes);

  // Inside a transaction block too, even with this GUC set explicitly.
  ASSERT_OK(conn.Execute("SET yb_enable_new_relation_fastpath_write_in_txn_blocks = on"));
  ASSERT_OK(conn.Execute("BEGIN"));
  ASSERT_OK(conn.Execute(
      "CREATE TABLE parent_off_block_tb AS SELECT generate_series(1, 100) AS id"));
  ASSERT_OK(conn.Execute("COMMIT"));
  ASSERT_EQ(ASSERT_RESULT(GetSkipIntentsCount()), initial_writes);
}

// Connection options are applied in the order the client lists them. With the cluster's
// yb_enable_new_relation_fastpath_write off, listing
// yb_enable_new_relation_fastpath_write_in_txn_blocks first must not refuse the connection, since
// the final values are valid. The same holds for SET, which Connection Manager replays in an order
// of its own.
TEST_F(SkipIntentsFastpathDisabledTest, TestConnectionOptionsOrder) {
  constexpr auto kParentGuc = "yb_enable_new_relation_fastpath_write";
  constexpr auto kInTxnBlocksGuc = "yb_enable_new_relation_fastpath_write_in_txn_blocks";
  {
    auto conn = ASSERT_RESULT(Connect());
    ASSERT_EQ(ASSERT_RESULT(conn.FetchRow<std::string>(Format("SHOW $0", kParentGuc))), "off");
  }
  auto conn = ASSERT_RESULT(ConnectUsingString(Format(
      "host=$0 port=$1 user=$2 options='-c $3=on -c $4=on'",
      pg_ts->bind_host(), pg_ts->ysql_port(), PGConnSettings::kDefaultUser, kInTxnBlocksGuc,
      kParentGuc)));
  ASSERT_EQ(ASSERT_RESULT(conn.FetchRow<std::string>(Format("SHOW $0", kParentGuc))), "on");
  ASSERT_EQ(ASSERT_RESULT(conn.FetchRow<std::string>(Format("SHOW $0", kInTxnBlocksGuc))), "on");

  ASSERT_OK(conn.ExecuteFormat("SET $0 = off", kInTxnBlocksGuc));
  ASSERT_OK(conn.ExecuteFormat("SET $0 = off", kParentGuc));
  ASSERT_OK(conn.ExecuteFormat("SET $0 = on", kInTxnBlocksGuc));
  ASSERT_OK(conn.ExecuteFormat("SET $0 = on", kParentGuc));
  ASSERT_EQ(ASSERT_RESULT(conn.FetchRow<std::string>(Format("SHOW $0", kInTxnBlocksGuc))), "on");
}

// Cluster without transactional DDL, where the in-txn-block fastpath cannot apply.
class SkipIntentsNoDdlTxnBlockTest : public SkipIntentsMetricTest {
 protected:
  void UpdateMiniClusterOptions(ExternalMiniClusterOptions* options) override {
    SkipIntentsMetricTest::UpdateMiniClusterOptions(options);
    for (auto* flags : {&options->extra_master_flags, &options->extra_tserver_flags}) {
      ToggleDDLMode(*flags, /* use_legacy = */ true);
    }
  }
};

TEST_F(SkipIntentsNoDdlTxnBlockTest, TestGucRequiresDdlTransactionBlock) {
  auto conn = ASSERT_RESULT(Connect());

  auto result = conn.Execute("SET yb_enable_new_relation_fastpath_write_in_txn_blocks = on");
  ASSERT_NOK(result);
  ASSERT_STR_CONTAINS(result.ToString(), "yb_ddl_transaction_block_enabled is disabled");
}

TEST_P(SkipIntentsIsolationTest, TestSkipIntentsInDoBlock) {
  auto conn = ASSERT_RESULT(ConnectAtIsolation());

  auto initial_writes = ASSERT_RESULT(GetSkipIntentsCount());

  // Execute a DO block that creates a table and inserts multiple rows.
  // We expect this to use skip-intents.
  ASSERT_OK(conn.Execute(
      "DO $$ BEGIN\n"
      "  CREATE TABLE do_block_test (id INT PRIMARY KEY);\n"
      "  INSERT INTO do_block_test SELECT generate_series(1, 100);\n"
      "END $$;"));

  auto final_writes = ASSERT_RESULT(GetSkipIntentsCount());
  ASSERT_GT(final_writes, initial_writes);
}

TEST_P(SkipIntentsIsolationTest, TestSkipIntentsInCallProcedure) {
  auto conn = ASSERT_RESULT(ConnectAtIsolation());

  // Create the procedure outside
  ASSERT_OK(conn.Execute(
      "CREATE OR REPLACE PROCEDURE my_procedure() AS $$\n"
      "BEGIN\n"
      "  CREATE TABLE call_proc_test (id INT PRIMARY KEY);\n"
      "  INSERT INTO call_proc_test SELECT generate_series(1, 100);\n"
      "END;\n"
      "$$ LANGUAGE plpgsql;"));

  auto initial_writes = ASSERT_RESULT(GetSkipIntentsCount());

  // Execute the CALL statement. We expect this to use skip-intents.
  ASSERT_OK(conn.Execute("CALL my_procedure()"));

  auto final_writes = ASSERT_RESULT(GetSkipIntentsCount());
  ASSERT_GT(final_writes, initial_writes);
}

TEST_P(SkipIntentsIsolationTest, TestSkipIntentsInNestedDoBlock) {
  auto conn = ASSERT_RESULT(ConnectAtIsolation());

  ASSERT_OK(conn.Execute(
      "CREATE OR REPLACE PROCEDURE inner_procedure_for_do() AS $$\n"
      "BEGIN\n"
      "  CREATE TABLE nested_do_test (id INT PRIMARY KEY);\n"
      "  INSERT INTO nested_do_test SELECT generate_series(1, 100);\n"
      "END;\n"
      "$$ LANGUAGE plpgsql;"));

  auto initial_writes = ASSERT_RESULT(GetSkipIntentsCount());

  // Execute a DO block that calls the procedure, so the CREATE TABLE and the INSERT run
  // two SPI levels deep. Nesting does not disable the optimization: the inner INSERT is a
  // statement of its own and reads/writes at its own in_txn_limit.
  ASSERT_OK(conn.Execute(
      "DO $$ BEGIN\n"
      "  CALL inner_procedure_for_do();\n"
      "END $$;"));

  auto final_writes = ASSERT_RESULT(GetSkipIntentsCount());
  ASSERT_GT(final_writes, initial_writes);
}

TEST_P(SkipIntentsIsolationTest, TestSkipIntentsInNestedCallProcedure) {
  auto conn = ASSERT_RESULT(ConnectAtIsolation());

  ASSERT_OK(conn.Execute(
      "CREATE OR REPLACE PROCEDURE inner_procedure_for_call() AS $$\n"
      "BEGIN\n"
      "  CREATE TABLE nested_call_test (id INT PRIMARY KEY);\n"
      "  INSERT INTO nested_call_test SELECT generate_series(1, 100);\n"
      "END;\n"
      "$$ LANGUAGE plpgsql;"));

  ASSERT_OK(conn.Execute(
      "CREATE OR REPLACE PROCEDURE outer_procedure_for_call() AS $$\n"
      "BEGIN\n"
      "  CALL inner_procedure_for_call();\n"
      "END;\n"
      "$$ LANGUAGE plpgsql;"));

  auto initial_writes = ASSERT_RESULT(GetSkipIntentsCount());

  // Execute the CALL statement, which calls the inner procedure, so the CREATE TABLE and the
  // INSERT run two SPI levels deep and must still use the optimization.
  ASSERT_OK(conn.Execute("CALL outer_procedure_for_call()"));

  auto final_writes = ASSERT_RESULT(GetSkipIntentsCount());
  ASSERT_GT(final_writes, initial_writes);
}

TEST_P(SkipIntentsIsolationTest, TestSkipIntentsWithBuiltinVolatileFunctions) {
  auto conn = ASSERT_RESULT(ConnectAtIsolation());

  ASSERT_OK(conn.Execute("BEGIN"));
  ASSERT_OK(conn.Execute(
      "CREATE TABLE new_table_builtin (id UUID PRIMARY KEY, "
      "created_at TIMESTAMP, random_val DOUBLE PRECISION)"));

  auto initial_writes = ASSERT_RESULT(GetSkipIntentsCount());

  ASSERT_OK(conn.Execute(
      "INSERT INTO new_table_builtin (id, created_at, random_val)\n"
      "SELECT gen_random_uuid(), clock_timestamp(), random()\n"
      "FROM generate_series(1, 10000)"));

  auto final_writes = ASSERT_RESULT(GetSkipIntentsCount());
  ASSERT_GT(final_writes, initial_writes);

  ASSERT_OK(conn.Execute("COMMIT"));
}

TEST_P(SkipIntentsIsolationTest, TestSkipIntentsWithUserVolatileFunctionInReturning) {
  auto conn = ASSERT_RESULT(ConnectAtIsolation());

  ASSERT_OK(conn.Execute("BEGIN"));
  ASSERT_OK(conn.Execute("CREATE TABLE new_table_user_vol (id INT PRIMARY KEY)"));
  ASSERT_OK(conn.Execute(
      "CREATE OR REPLACE FUNCTION my_func_that_reads_new_table() RETURNS INT AS $$\n"
      "BEGIN\n"
      "  RETURN (SELECT count(*) FROM new_table_user_vol);\n"
      "END;\n"
      "$$ LANGUAGE plpgsql VOLATILE;"));

  auto initial_writes = ASSERT_RESULT(GetSkipIntentsCount());

  // INSERT with a user-defined volatile function in the RETURNING clause that reads the
  // table just written via the fastpath. The read is the first read operation of the
  // statement, so the in_txn_limit is picked only after the buffered INSERT has been
  // flushed and the read observes the inserted row (see the in_txn_limit section of
  // src/yb/yql/pggate/README and GHI #10142).
  auto res = ASSERT_RESULT(conn.FetchRow<int32_t>(
      "INSERT INTO new_table_user_vol VALUES (1) RETURNING my_func_that_reads_new_table()"));
  ASSERT_EQ(res, 1); // RETURNING is evaluated after the tuple is inserted

  auto final_writes = ASSERT_RESULT(GetSkipIntentsCount());
  ASSERT_GT(final_writes, initial_writes);

  ASSERT_OK(conn.Execute("COMMIT"));
}

TEST_P(SkipIntentsIsolationTest, TestAlterTableRewriteWithTrigger) {
  auto conn = ASSERT_RESULT(ConnectAtIsolation());

  // 1. Setup: Create a table with a trigger and populate it
  ASSERT_OK(conn.Execute("CREATE TABLE rewrite_trigger_test (id INT PRIMARY KEY, val INT)"));
  ASSERT_OK(conn.Execute(
      "CREATE OR REPLACE FUNCTION dummy_trigger_func() RETURNS TRIGGER AS $$\n"
      "BEGIN\n"
      "  RETURN NEW;\n"
      "END;\n"
      "$$ LANGUAGE plpgsql;"));
  ASSERT_OK(conn.Execute(
      "CREATE TRIGGER my_dummy_trigger BEFORE INSERT ON rewrite_trigger_test "
      "FOR EACH ROW EXECUTE PROCEDURE dummy_trigger_func()"));

  ASSERT_OK(conn.Execute(
      "INSERT INTO rewrite_trigger_test SELECT g, g FROM generate_series(1, 100) g"));

  auto initial_writes = ASSERT_RESULT(GetSkipIntentsCount());

  // 2. Trigger Rewrite: Add a new column with a volatile default
  // This requires a table rewrite. The original relation has a trigger, and the
  // DEFAULT expression uses a volatile function (random()).
  //
  // During an ALTER TABLE rewrite (ATRewriteTable), PostgreSQL creates a *transient*
  // physical heap to copy the data into, and that heap is created by this transaction,
  // so its rows are written via the fastpath. Neither the trigger on the original
  // relation nor the volatile default can observe an inconsistent state, because the
  // rewrite scan reads the original relation while the writes go to the transient heap.
  auto s = conn.Execute(
      "ALTER TABLE rewrite_trigger_test "
      "ADD COLUMN rand_val DOUBLE PRECISION DEFAULT random()");

  // Verify the statement succeeded
  ASSERT_OK(s);

  auto final_writes = ASSERT_RESULT(GetSkipIntentsCount());
  LOG(INFO) << CURRENT_TEST_NAME() << " | Writes: "
            << initial_writes << " -> " << final_writes;

  ASSERT_GT(final_writes, initial_writes);
}

TEST_P(SkipIntentsIsolationTest, TestAlterTableRewriteWithUserVolatileFunction) {
  auto conn = ASSERT_RESULT(ConnectAtIsolation());

  // 1. Setup: Create a table
  ASSERT_OK(conn.Execute("CREATE TABLE rewrite_user_vol_test (id INT PRIMARY KEY, val INT)"));
  ASSERT_OK(conn.Execute(
      "INSERT INTO rewrite_user_vol_test SELECT g, g FROM generate_series(1, 100) g"));

  // Create a user-defined volatile function
  ASSERT_OK(conn.Execute(
      "CREATE OR REPLACE FUNCTION my_volatile_func() RETURNS DOUBLE PRECISION AS $$\n"
      "BEGIN\n"
      "  RETURN random();\n"
      "END;\n"
      "$$ LANGUAGE plpgsql VOLATILE;"));

  auto initial_writes = ASSERT_RESULT(GetSkipIntentsCount());

  // 2. Trigger Rewrite: Add a new column whose default calls a user-defined volatile
  // function. The rewrite must still use the optimization for the transient heap.
  auto s = conn.Execute(
      "ALTER TABLE rewrite_user_vol_test "
      "ADD COLUMN rand_val DOUBLE PRECISION DEFAULT my_volatile_func()");

  // Verify the statement succeeded
  ASSERT_OK(s);

  auto final_writes = ASSERT_RESULT(GetSkipIntentsCount());
  LOG(INFO) << CURRENT_TEST_NAME() << " | Writes: "
            << initial_writes << " -> " << final_writes;

  // The rewrite copies all 100 rows into the transient heap created by ATRewriteTable in
  // this transaction, so each of them is written via the fastpath.
  ASSERT_EQ(final_writes, initial_writes + 100);
}

TEST_P(SkipIntentsIsolationTest, TestCursorOnFastpathRelation) {
  auto conn = ASSERT_RESULT(ConnectAtIsolation());

  auto baseline_writes = ASSERT_RESULT(GetSkipIntentsCount());

  ASSERT_OK(conn.Execute("BEGIN"));
  ASSERT_OK(conn.Execute("CREATE TABLE cursor_tb (id INT PRIMARY KEY)"));

  // The cursor is declared before any row exists. The portal picks the in_txn_limit for
  // its reads at the first FETCH rather than at DECLARE, so the rows written below are
  // visible to it.
  ASSERT_OK(conn.Execute("DECLARE cur CURSOR FOR SELECT id FROM cursor_tb ORDER BY id"));

  ASSERT_OK(conn.Execute("INSERT INTO cursor_tb SELECT generate_series(1, 100)"));
  auto writes_after_insert = ASSERT_RESULT(GetSkipIntentsCount());

  auto first_batch = ASSERT_RESULT(conn.FetchRows<int32_t>("FETCH 10 FROM cur"));
  ASSERT_EQ(first_batch.size(), 10);
  ASSERT_EQ(first_batch.front(), 1);
  ASSERT_EQ(first_batch.back(), 10);

  // Reading a fastpath relation through a cursor must not disable the optimization, so
  // the writes of this second INSERT still take the fastpath.
  ASSERT_OK(conn.Execute("INSERT INTO cursor_tb SELECT generate_series(101, 150)"));
  auto writes_after_second_insert = ASSERT_RESULT(GetSkipIntentsCount());

  // The portal's in_txn_limit was frozen by the first FETCH, so the rows written after
  // that FETCH are not visible to the remaining FETCHes.
  auto rest = ASSERT_RESULT(conn.FetchRows<int32_t>("FETCH ALL FROM cur"));
  ASSERT_EQ(rest.size(), 90);
  ASSERT_EQ(rest.front(), 11);
  ASSERT_EQ(rest.back(), 100);

  ASSERT_OK(conn.Execute("CLOSE cur"));
  ASSERT_OK(conn.Execute("COMMIT"));

  LOG(INFO) << CURRENT_TEST_NAME() << " | Writes: " << baseline_writes
            << " -> after_insert: " << writes_after_insert
            << " -> after_second_insert: " << writes_after_second_insert;

  ASSERT_GT(writes_after_insert, baseline_writes);
  ASSERT_GT(writes_after_second_insert, writes_after_insert);

  auto count = ASSERT_RESULT(conn.FetchRow<PGUint64>("SELECT count(*) FROM cursor_tb"));
  ASSERT_EQ(count, 150);
}

TEST_P(SkipIntentsIsolationTest, TestCursorWithHoldOnFastpathRelation) {
  auto conn = ASSERT_RESULT(ConnectAtIsolation());

  auto baseline_writes = ASSERT_RESULT(GetSkipIntentsCount());

  ASSERT_OK(conn.Execute("BEGIN"));
  ASSERT_OK(conn.Execute("CREATE TABLE cursor_hold_tb (id INT PRIMARY KEY)"));
  ASSERT_OK(conn.Execute("INSERT INTO cursor_hold_tb SELECT generate_series(1, 100)"));
  auto writes_after_insert = ASSERT_RESULT(GetSkipIntentsCount());

  // COMMIT converts the holdable portal into a static one: PersistHoldablePortal runs the
  // cursor's query and drains every row into the portal's tuplestore. That run happens
  // inside CommitTransaction, while the transaction that created the relation is still
  // open, so it reads the rows written via the fastpath. The FETCH below then only reads
  // back the tuplestore.
  ASSERT_OK(conn.Execute(
      "DECLARE cur_hold CURSOR WITH HOLD FOR SELECT id FROM cursor_hold_tb ORDER BY id"));
  ASSERT_OK(conn.Execute("COMMIT"));

  LOG(INFO) << CURRENT_TEST_NAME() << " | Writes: " << baseline_writes << " -> "
            << writes_after_insert;

  ASSERT_GT(writes_after_insert, baseline_writes);

  // This FETCH runs after COMMIT and serves entirely from the tuplestore, so it issues no
  // DocDB read. It is a plain PostgreSQL check that materialization preserved every row,
  // not a check of the optimization: the rows are ordinary committed rows by now.
  auto rows = ASSERT_RESULT(conn.FetchRows<int32_t>("FETCH ALL FROM cur_hold"));
  ASSERT_EQ(rows.size(), 100);
  ASSERT_EQ(rows.front(), 1);
  ASSERT_EQ(rows.back(), 100);
  ASSERT_OK(conn.Execute("CLOSE cur_hold"));
}

TEST_P(SkipIntentsIsolationTest, TestAbortedSubtxnWrite) {
  auto conn = ASSERT_RESULT(ConnectAtIsolation());

  for (bool fastpath_enabled : {true, false}) {
    ASSERT_OK(conn.ExecuteFormat(
        "SET yb_enable_new_relation_fastpath_write_in_txn_blocks = $0", fastpath_enabled));

    std::string table = fastpath_enabled ? "subtxn_abort_t" : "subtxn_abort_ctl_t";
    ASSERT_OK(conn.Execute("BEGIN"));
    ASSERT_OK(conn.ExecuteFormat("CREATE TABLE $0 (k INT PRIMARY KEY)", table));
    ASSERT_OK(conn.ExecuteFormat("INSERT INTO $0 VALUES (0)", table));
    auto skips_before = ASSERT_RESULT(GetSkipIntentsCount());
    ASSERT_OK(conn.ExecuteFormat(
        "DO $$$$ BEGIN\n"
        "  INSERT INTO $0 VALUES (1);\n"
        "  PERFORM 1 / 0;\n"
        "EXCEPTION WHEN division_by_zero THEN NULL;\n"
        "END $$$$", table));
    auto skips_after = ASSERT_RESULT(GetSkipIntentsCount());
    ASSERT_OK(conn.Execute("COMMIT"));

    // Machine check: the INSERT inside the EXCEPTION block must not have used the fastpath
    // due to implicit savepoint associated with EXCEPTION block.
    ASSERT_EQ(skips_after - skips_before, 0);

    // Correctness check (PostgreSQL semantics): only row 0 must be visible.
    auto rows = ASSERT_RESULT(conn.FetchRows<int32_t>(
        Format("SELECT k FROM $0 ORDER BY k", table)));
    ASSERT_EQ(rows, (std::vector<int32_t>{0}))
        << "a row written inside an aborted subtransaction is visible after commit with fastpath="
        << fastpath_enabled;
  }
}

/*
 * A statement that stops taking the fastpath -- after a savepoint, a non-top-level DDL or CDC --
 * carries the transaction again, and the transaction's read time can be below the hybrid time at
 * which an earlier fastpath write landed in the regular db. Reading at the statement's
 * in_txn_limit instead is what keeps those rows visible. Each test below fails without it.
 *
 * The gap is widest under Repeatable Read, which holds one read time for the life of the
 * transaction, but nothing here depends on that: the rows have to be visible at either level.
 */
TEST_P(SkipIntentsIsolationTest, VisibilityAfterSavepoint) {
  auto conn = ASSERT_RESULT(ConnectAtIsolation());

  auto baseline_writes = ASSERT_RESULT(GetSkipIntentsCount());

  ASSERT_OK(conn.Execute("BEGIN"));
  ASSERT_OK(conn.Execute("CREATE TABLE rr_savepoint (id INT PRIMARY KEY)"));
  ASSERT_OK(conn.Execute("INSERT INTO rr_savepoint SELECT generate_series(1, 100)"));
  auto writes_after_insert = ASSERT_RESULT(GetSkipIntentsCount());
  ASSERT_GT(writes_after_insert, baseline_writes)
      << "The fastpath should apply inside a transaction block";

  // The savepoint disables the optimization for the rest of the transaction.
  ASSERT_OK(conn.Execute("SAVEPOINT sp"));

  ASSERT_EQ(ASSERT_RESULT(conn.FetchRow<PGUint64>("SELECT count(*) FROM rr_savepoint")), 100)
      << "Rows written via the fastpath must stay visible after the optimization is disabled";

  // This write goes to the intents db. The reads below have to see both it and the rows that are
  // already in the regular db.
  ASSERT_OK(conn.Execute("INSERT INTO rr_savepoint SELECT generate_series(101, 150)"));
  auto writes_after_second_insert = ASSERT_RESULT(GetSkipIntentsCount());
  ASSERT_EQ(writes_after_second_insert, writes_after_insert)
      << "A write after a savepoint must not take the fastpath";

  ASSERT_EQ(ASSERT_RESULT(conn.FetchRow<PGUint64>("SELECT count(*) FROM rr_savepoint")), 150);

  ASSERT_OK(conn.Execute("COMMIT"));

  ASSERT_EQ(ASSERT_RESULT(conn.FetchRow<PGUint64>("SELECT count(*) FROM rr_savepoint")), 150);
}

TEST_P(SkipIntentsIsolationTest, CursorAcrossSavepoint) {
  auto conn = ASSERT_RESULT(ConnectAtIsolation());

  auto baseline_writes = ASSERT_RESULT(GetSkipIntentsCount());

  ASSERT_OK(conn.Execute("BEGIN"));
  ASSERT_OK(conn.Execute("CREATE TABLE rr_cursor (id INT PRIMARY KEY)"));
  ASSERT_OK(conn.Execute("DECLARE cur CURSOR FOR SELECT id FROM rr_cursor ORDER BY id"));
  ASSERT_OK(conn.Execute("INSERT INTO rr_cursor SELECT generate_series(1, 20)"));
  auto writes_after_insert = ASSERT_RESULT(GetSkipIntentsCount());
  ASSERT_GT(writes_after_insert, baseline_writes);

  ASSERT_OK(conn.Execute("SAVEPOINT sp"));

  // The portal picks its in_txn_limit at this first FETCH, above the fastpath write. Collapsing
  // the uncertainty window onto that read time also keeps the FETCH from asking for a read
  // restart, which the query layer cannot honour once the transaction has skipped intents.
  auto rows = ASSERT_RESULT(conn.FetchRows<int32_t>("FETCH ALL FROM cur"));
  ASSERT_EQ(rows.size(), 20);
  ASSERT_EQ(rows.front(), 1);
  ASSERT_EQ(rows.back(), 20);

  ASSERT_OK(conn.Execute("CLOSE cur"));
  ASSERT_OK(conn.Execute("COMMIT"));

  auto count = ASSERT_RESULT(conn.FetchRow<PGUint64>("SELECT count(*) FROM rr_cursor"));
  ASSERT_EQ(count, 20);
}

TEST_P(SkipIntentsIsolationTest, RollbackToSavepoint) {
  auto conn = ASSERT_RESULT(ConnectAtIsolation());

  auto baseline_writes = ASSERT_RESULT(GetSkipIntentsCount());

  ASSERT_OK(conn.Execute("BEGIN"));
  ASSERT_OK(conn.Execute("CREATE TABLE rr_rollback (id INT PRIMARY KEY)"));
  ASSERT_OK(conn.Execute("INSERT INTO rr_rollback SELECT generate_series(1, 10)"));
  auto writes_after_insert = ASSERT_RESULT(GetSkipIntentsCount());
  ASSERT_GT(writes_after_insert, baseline_writes);

  ASSERT_OK(conn.Execute("SAVEPOINT sp"));
  ASSERT_OK(conn.Execute("INSERT INTO rr_rollback SELECT generate_series(11, 20)"));
  ASSERT_OK(conn.Execute("ROLLBACK TO SAVEPOINT sp"));

  // The rows written before the savepoint are in the regular db and cannot be rolled back, which
  // is precisely why the savepoint disabled the optimization; the ones written after it were
  // intents and are gone.
  auto rows = ASSERT_RESULT(conn.FetchRows<int32_t>("SELECT id FROM rr_rollback ORDER BY id"));
  ASSERT_EQ(rows.size(), 10);
  ASSERT_EQ(rows.back(), 10);

  ASSERT_OK(conn.Execute("COMMIT"));

  auto count = ASSERT_RESULT(conn.FetchRow<PGUint64>("SELECT count(*) FROM rr_rollback"));
  ASSERT_EQ(count, 10);
}

// A write's own reads -- the uniqueness check here -- have to cross the boundary too. Row 1 is
// written through the fastpath into the regular db, above the transaction read time; the savepoint
// then disables the optimization, so the second INSERT is transactional. Its duplicate key check
// only finds row 1 if the operation reads at in_txn_limit rather than at the
// transaction read time, so without that the duplicate is silently accepted.
TEST_P(SkipIntentsIsolationTest, DuplicateKeyCheckCrossesFastpathBoundary) {
  auto conn = ASSERT_RESULT(ConnectAtIsolation());

  auto baseline_writes = ASSERT_RESULT(GetSkipIntentsCount());

  ASSERT_OK(conn.Execute("BEGIN"));
  ASSERT_OK(conn.Execute("CREATE TABLE dup_key_t (k INT PRIMARY KEY)"));
  ASSERT_OK(conn.Execute("INSERT INTO dup_key_t VALUES (1)"));
  auto writes_after_first = ASSERT_RESULT(GetSkipIntentsCount());
  ASSERT_GT(writes_after_first, baseline_writes)
      << "The first INSERT should take the write fastpath";

  ASSERT_OK(conn.Execute("SAVEPOINT sp"));

  auto status = conn.Execute("INSERT INTO dup_key_t VALUES (1)");
  ASSERT_NOK(status) << "The duplicate key must be detected across the fastpath boundary";
  ASSERT_STR_CONTAINS(status.ToString(), "duplicate key value violates unique constraint");

  auto writes_after_second = ASSERT_RESULT(GetSkipIntentsCount());
  ASSERT_EQ(writes_after_second, writes_after_first)
      << "The INSERT after the savepoint must not use the fastpath";

  ASSERT_OK(conn.Execute("ROLLBACK"));

  // The row written before the savepoint is in the regular db and survives the rollback of the
  // aborted statement; the transaction as a whole is rolled back, so the table is gone.
  ASSERT_NOK(conn.Fetch("SELECT k FROM dup_key_t"));
}

// An index created in a transaction block on a table that existed before it is written like the
// table, through the intents db: a read through the index is not at in_txn_limit, so it would
// not see rows written on the fastpath when the transaction's snapshot is older than the build
// (#36505).
class SkipIntentsNewIndexOnExistingTableTest : public SkipIntentsIsolationTest {
 protected:
  static constexpr auto kNumRows = 1000;
  static constexpr auto kNumDistinct = 100;
  static constexpr auto kRowsPerValue = kNumRows / kNumDistinct;

  void SetUp() override {
    SkipIntentsIsolationTest::SetUp();
    auto conn = ASSERT_RESULT(Connect());
    ASSERT_OK(conn.Execute("CREATE TABLE t (k INT PRIMARY KEY, c INT, u INT)"));
    ASSERT_OK(conn.ExecuteFormat(
        "INSERT INTO t SELECT g, g % $0, g FROM generate_series(1, $1) g",
        kNumDistinct, kNumRows));
  }

  // Starts a transaction and makes it pick its snapshot. The sleep that follows puts anything
  // the transaction would write on the fastpath outside the clock skew window of that snapshot,
  // where a read at the snapshot silently misses it instead of asking for a restart.
  Result<PGConn> BeginWithOldSnapshot() {
    auto conn = VERIFY_RESULT(ConnectAtIsolation());
    RETURN_NOT_OK(conn.Execute("BEGIN"));
    SCHECK_EQ(
        VERIFY_RESULT(conn.FetchRow<PGUint64>("SELECT count(*) FROM t")), kNumRows,
        IllegalState, "Unexpected row count");
    SleepFor(1s * kTimeMultiplier);
    RETURN_NOT_OK(conn.Execute("SET LOCAL enable_seqscan = off"));
    RETURN_NOT_OK(conn.Execute("SET LOCAL enable_bitmapscan = off"));
    return conn;
  }

  Status BuildWithoutFastpath(PGConn& conn, const std::string& ddl) {
    const auto writes_before = VERIFY_RESULT(GetSkipIntentsCount());
    RETURN_NOT_OK(conn.Execute(ddl));
    SCHECK_EQ(
        VERIFY_RESULT(GetSkipIntentsCount()), writes_before, IllegalState,
        "The index was built on the fastpath");
    return Status::OK();
  }
};

INSTANTIATE_TEST_SUITE_P(, SkipIntentsNewIndexOnExistingTableTest,
    ::testing::Values("READ COMMITTED", "REPEATABLE READ"), IsolationSuffix);

TEST_P(SkipIntentsNewIndexOnExistingTableTest, ScanAndModifyThroughIndex) {
  auto conn = ASSERT_RESULT(BeginWithOldSnapshot());
  ASSERT_OK(BuildWithoutFastpath(conn, "CREATE INDEX t_c ON t (c)"));

  const auto index_only_query = "SELECT count(*) FROM t WHERE c = 5";
  ASSERT_TRUE(ASSERT_RESULT(conn.HasScanType(index_only_query, "Index Only")));
  ASSERT_EQ(ASSERT_RESULT(conn.FetchRow<PGUint64>(index_only_query)), kRowsPerValue);

  const auto index_query = "SELECT k FROM t WHERE c = 5 ORDER BY k";
  ASSERT_TRUE(ASSERT_RESULT(conn.HasScanType(index_query, "Index")));
  ASSERT_EQ(ASSERT_RESULT(conn.FetchRows<int32_t>(index_query)).size(), kRowsPerValue);

  ASSERT_EQ(
      ASSERT_RESULT(conn.FetchRows<int32_t>("UPDATE t SET c = -1 WHERE c = 5 RETURNING k")).size(),
      kRowsPerValue);
  ASSERT_EQ(
      ASSERT_RESULT(conn.FetchRows<int32_t>("DELETE FROM t WHERE c = 6 RETURNING k")).size(),
      kRowsPerValue);
  ASSERT_OK(conn.ExecuteFormat("INSERT INTO t VALUES ($0, 777, $0)", kNumRows + 1));
  ASSERT_EQ(ASSERT_RESULT(conn.FetchRow<PGUint64>("SELECT count(*) FROM t WHERE c = 777")), 1);
  ASSERT_EQ(ASSERT_RESULT(conn.FetchRow<PGUint64>(index_only_query)), 0);
  ASSERT_EQ(
      ASSERT_RESULT(conn.FetchRow<PGUint64>("SELECT count(*) FROM t WHERE c = -1")),
      kRowsPerValue);
  ASSERT_OK(conn.Execute("COMMIT"));

  ASSERT_OK(conn.Execute("SET enable_seqscan = off"));
  ASSERT_EQ(ASSERT_RESULT(conn.FetchRow<PGUint64>(index_only_query)), 0);
  ASSERT_EQ(ASSERT_RESULT(conn.FetchRow<PGUint64>("SELECT count(*) FROM t WHERE c = 6")), 0);
  ASSERT_EQ(
      ASSERT_RESULT(conn.FetchRow<PGUint64>("SELECT count(*) FROM t WHERE c = -1")),
      kRowsPerValue);
  ASSERT_EQ(ASSERT_RESULT(conn.FetchRow<PGUint64>("SELECT count(*) FROM t WHERE c = 777")), 1);
}

TEST_P(SkipIntentsNewIndexOnExistingTableTest, UniqueConstraintArbiter) {
  auto conn = ASSERT_RESULT(BeginWithOldSnapshot());
  ASSERT_OK(BuildWithoutFastpath(conn, "ALTER TABLE t ADD CONSTRAINT t_u_key UNIQUE (u)"));

  ASSERT_OK(conn.ExecuteFormat(
      "INSERT INTO t VALUES ($0, 1, 5) ON CONFLICT (u) DO NOTHING", kNumRows + 1));
  ASSERT_EQ(ASSERT_RESULT(conn.FetchRow<PGUint64>("SELECT count(*) FROM t")), kNumRows);
  auto status = conn.ExecuteFormat("INSERT INTO t VALUES ($0, 1, 5)", kNumRows + 1);
  ASSERT_NOK(status);
  ASSERT_STR_CONTAINS(status.ToString(), "duplicate key value violates unique constraint");
  ASSERT_OK(conn.Execute("ROLLBACK"));
}

TEST_P(SkipIntentsNewIndexOnExistingTableTest, UniqueConstraintForeignKey) {
  auto conn = ASSERT_RESULT(BeginWithOldSnapshot());
  ASSERT_OK(BuildWithoutFastpath(conn, "ALTER TABLE t ADD CONSTRAINT t_u_key UNIQUE (u)"));
  ASSERT_OK(conn.Execute("CREATE TABLE ch (id INT PRIMARY KEY, u INT REFERENCES t (u))"));
  ASSERT_OK(conn.Execute("INSERT INTO ch VALUES (1, 5)"));
  auto status = conn.ExecuteFormat("INSERT INTO ch VALUES (2, $0)", kNumRows + 1);
  ASSERT_NOK(status);
  ASSERT_STR_CONTAINS(status.ToString(), "violates foreign key constraint");
  ASSERT_OK(conn.Execute("ROLLBACK"));
}

// A top-level statement is not always the last one of its transaction: an event trigger, or the
// next statement of a pipeline, can read the index after it.
TEST_P(SkipIntentsNewIndexOnExistingTableTest, TopLevelBuild) {
  auto conn = ASSERT_RESULT(ConnectAtIsolation());
  ASSERT_OK(BuildWithoutFastpath(conn, "CREATE INDEX NONCONCURRENTLY t_c ON t (c)"));
  ASSERT_OK(conn.Execute("SET enable_seqscan = off"));
  ASSERT_EQ(
      ASSERT_RESULT(conn.FetchRow<PGUint64>("SELECT count(*) FROM t WHERE c = 5")), kRowsPerValue);
}

TEST_P(SkipIntentsNewIndexOnExistingTableTest, PartitionedTable) {
  auto setup_conn = ASSERT_RESULT(Connect());
  ASSERT_OK(setup_conn.Execute(
      "CREATE TABLE pt (k INT, c INT, PRIMARY KEY (k)) PARTITION BY RANGE (k)"));
  ASSERT_OK(setup_conn.Execute("CREATE TABLE pt_1 PARTITION OF pt FOR VALUES FROM (1) TO (501)"));
  ASSERT_OK(setup_conn.Execute(
      "CREATE TABLE pt_2 PARTITION OF pt FOR VALUES FROM (501) TO (1001)"));
  ASSERT_OK(setup_conn.ExecuteFormat(
      "INSERT INTO pt SELECT g, g % $0 FROM generate_series(1, $1) g", kNumDistinct, kNumRows));

  auto conn = ASSERT_RESULT(BeginWithOldSnapshot());
  ASSERT_OK(BuildWithoutFastpath(conn, "CREATE INDEX pt_c ON pt (c)"));
  const auto query = "SELECT count(*) FROM pt WHERE c = 5";
  ASSERT_TRUE(ASSERT_RESULT(conn.HasScanType(query, "Index Only")));
  ASSERT_EQ(ASSERT_RESULT(conn.FetchRow<PGUint64>(query)), kRowsPerValue);
  ASSERT_OK(conn.Execute("COMMIT"));
}

// A table is rewritten in a transaction, then rewritten again in a savepoint that is rolled back.
// Rows that the transaction loaded between the two rewrites must stay visible to it (#40578).
// 1. Take the transaction's snapshot, then TRUNCATE the table and reload it on the fastpath.
// 2. Rewrite the table again in a savepoint and roll back to it.
// 3. Read and modify the reloaded rows in the same transaction.
// 4. Commit and check that the modifications were applied.
TEST_P(SkipIntentsIsolationTest, RollbackToSavepointAfterSecondRewrite) {
  constexpr auto kNumRows = 100;
  auto conn = ASSERT_RESULT(ConnectAtIsolation());

  for (const std::string rewrite : {"TRUNCATE t", "ALTER TABLE t ALTER COLUMN v TYPE BIGINT"}) {
    SCOPED_TRACE(rewrite);
    ASSERT_OK(conn.Execute("DROP TABLE IF EXISTS t"));
    ASSERT_OK(conn.Execute("CREATE TABLE t (k INT PRIMARY KEY, v INT)"));
    ASSERT_OK(conn.Execute("CREATE INDEX NONCONCURRENTLY t_v ON t (v)"));
    ASSERT_OK(conn.Execute("INSERT INTO t VALUES (0, 0)"));

    // Step 1
    ASSERT_OK(conn.Execute("BEGIN"));
    ASSERT_EQ(ASSERT_RESULT(conn.FetchRow<PGUint64>("SELECT count(*) FROM t")), 1);
    ASSERT_OK(conn.Execute("TRUNCATE t"));
    const auto writes_before = ASSERT_RESULT(GetSkipIntentsCount());
    ASSERT_OK(conn.ExecuteFormat("INSERT INTO t SELECT g, g FROM generate_series(1, $0) g",
                                 kNumRows));
    ASSERT_GT(ASSERT_RESULT(GetSkipIntentsCount()), writes_before);

    // Step 2
    ASSERT_OK(conn.Execute("SAVEPOINT sp"));
    ASSERT_OK(conn.Execute(rewrite));
    ASSERT_OK(conn.Execute("ROLLBACK TO SAVEPOINT sp"));

    // Step 3
    ASSERT_EQ(ASSERT_RESULT(conn.FetchRow<PGUint64>("SELECT count(*) FROM t")), kNumRows);
    ASSERT_EQ(ASSERT_RESULT(conn.FetchRow<int32_t>(
        "/*+ IndexScan(t t_v) */ SELECT k FROM t WHERE v = 5")), 5);
    ASSERT_EQ(ASSERT_RESULT(conn.FetchRow<int32_t>(
        "UPDATE t SET v = -1 WHERE k = 1 RETURNING k")), 1);
    ASSERT_EQ(ASSERT_RESULT(conn.FetchRow<int32_t>("DELETE FROM t WHERE k = 2 RETURNING k")), 2);
    ASSERT_OK(conn.Execute(
        "INSERT INTO t VALUES (3, 0) ON CONFLICT (k) DO UPDATE SET v = -3"));

    // Step 4
    ASSERT_OK(conn.Execute("COMMIT"));
    ASSERT_EQ(ASSERT_RESULT(conn.FetchRow<PGUint64>("SELECT count(*) FROM t")), kNumRows - 1);
    ASSERT_EQ(ASSERT_RESULT(conn.FetchRows<int32_t>("SELECT k FROM t WHERE v < 0 ORDER BY k")),
              (std::vector<int32_t>{1, 3}));
  }
}

// The same for a materialized view, with the second refresh rolled back by an EXCEPTION block.
// 1. Take the transaction's snapshot, then refresh the view on the fastpath.
// 2. Refresh it again in an EXCEPTION block that raises an error.
// 3. Copy the view to a new table in the same transaction and commit.
// 4. Check that the copy has every row of the view.
TEST_P(SkipIntentsIsolationTest, ExceptionBlockAfterSecondRefresh) {
  constexpr auto kNumRows = 100;
  auto conn = ASSERT_RESULT(ConnectAtIsolation());
  ASSERT_OK(conn.ExecuteFormat(
      "CREATE MATERIALIZED VIEW mv AS SELECT g AS k FROM generate_series(1, $0) g", kNumRows));

  // Step 1
  ASSERT_OK(conn.Execute("BEGIN"));
  ASSERT_EQ(ASSERT_RESULT(conn.FetchRow<PGUint64>("SELECT count(*) FROM mv")), kNumRows);
  const auto writes_before = ASSERT_RESULT(GetSkipIntentsCount());
  ASSERT_OK(conn.Execute("REFRESH MATERIALIZED VIEW mv"));
  ASSERT_GT(ASSERT_RESULT(GetSkipIntentsCount()), writes_before);

  // Step 2
  ASSERT_OK(conn.Execute(
      "DO $$ BEGIN\n"
      "  REFRESH MATERIALIZED VIEW mv;\n"
      "  PERFORM 1 / 0;\n"
      "EXCEPTION WHEN division_by_zero THEN NULL;\n"
      "END $$"));

  // Step 3
  ASSERT_OK(conn.Execute("CREATE TABLE mv_copy AS SELECT * FROM mv"));
  ASSERT_OK(conn.Execute("COMMIT"));

  // Step 4
  ASSERT_EQ(ASSERT_RESULT(conn.FetchRow<PGUint64>("SELECT count(*) FROM mv_copy")), kNumRows);
}

// An EXCEPTION block that only rewrites the table leaves the transaction back at top level with the
// fastpath still on, so later statements use it on the storage of the first rewrite.
// 1. Take the transaction's snapshot, then TRUNCATE the table and reload it on the fastpath.
// 2. TRUNCATE it again in an EXCEPTION block that raises an error.
// 3. Check that an INSERT takes the fastpath, then modify and lock the reloaded rows.
// 4. Write in a savepoint, roll back to it and check that only those writes are undone.
// 5. Commit and check the rows.
TEST_P(SkipIntentsIsolationTest, FastpathResumesAfterExceptionBlock) {
  constexpr auto kNumRows = 100;
  auto conn = ASSERT_RESULT(ConnectAtIsolation());
  ASSERT_OK(conn.Execute("CREATE TABLE t (k INT PRIMARY KEY, v INT)"));
  ASSERT_OK(conn.Execute("INSERT INTO t VALUES (0, 0)"));

  // Step 1
  ASSERT_OK(conn.Execute("BEGIN"));
  ASSERT_EQ(ASSERT_RESULT(conn.FetchRow<PGUint64>("SELECT count(*) FROM t")), 1);
  ASSERT_OK(conn.Execute("TRUNCATE t"));
  ASSERT_OK(conn.ExecuteFormat("INSERT INTO t SELECT g, g FROM generate_series(1, $0) g",
                               kNumRows));

  // Step 2
  ASSERT_OK(conn.Execute(
      "DO $$ BEGIN\n"
      "  TRUNCATE t;\n"
      "  PERFORM 1 / 0;\n"
      "EXCEPTION WHEN division_by_zero THEN NULL;\n"
      "END $$"));

  // Step 3
  const auto writes_before = ASSERT_RESULT(GetSkipIntentsCount());
  ASSERT_OK(conn.ExecuteFormat("INSERT INTO t VALUES ($0, 0)", kNumRows + 1));
  ASSERT_GT(ASSERT_RESULT(GetSkipIntentsCount()), writes_before);
  ASSERT_EQ(ASSERT_RESULT(conn.FetchRow<int32_t>(
      "UPDATE t SET v = -1 WHERE k = 1 RETURNING k")), 1);
  ASSERT_EQ(ASSERT_RESULT(conn.FetchRow<int32_t>("SELECT v FROM t WHERE k = 1 FOR UPDATE")), -1);
  ASSERT_EQ(ASSERT_RESULT(conn.FetchRow<int32_t>("DELETE FROM t WHERE k = 2 RETURNING k")), 2);

  // Step 4
  const std::string all_rows = "SELECT k, v FROM t ORDER BY k";
  const auto rows_before = ASSERT_RESULT((conn.FetchRows<int32_t, int32_t>(all_rows)));
  ASSERT_OK(conn.Execute("SAVEPOINT sp"));
  ASSERT_OK(conn.ExecuteFormat("INSERT INTO t VALUES ($0, 0)", kNumRows + 2));
  ASSERT_OK(conn.ExecuteFormat("UPDATE t SET v = -9 WHERE k IN (1, 3, $0)", kNumRows + 1));
  ASSERT_OK(conn.Execute("DELETE FROM t WHERE k = 4"));
  ASSERT_NE(ASSERT_RESULT((conn.FetchRows<int32_t, int32_t>(all_rows))), rows_before);
  ASSERT_OK(conn.Execute("ROLLBACK TO SAVEPOINT sp"));
  ASSERT_EQ(ASSERT_RESULT((conn.FetchRows<int32_t, int32_t>(all_rows))), rows_before);

  // Step 5
  ASSERT_OK(conn.Execute("COMMIT"));
  ASSERT_EQ(ASSERT_RESULT((conn.FetchRows<int32_t, int32_t>(all_rows))), rows_before);
  ASSERT_EQ(ASSERT_RESULT(conn.FetchRow<PGUint64>("SELECT count(*) FROM t")), kNumRows);
  ASSERT_EQ(ASSERT_RESULT(conn.FetchRows<int32_t>("SELECT k FROM t WHERE v <= 0 ORDER BY k")),
            (std::vector<int32_t>{1, kNumRows + 1}));
}

// A table that is back on its original storage still counts as not new in the transaction. Here t
// is rewritten only in the savepoint, so ROLLBACK TO returns t to the storage it had before the
// transaction and resets both rd_newRelfilelocatorSubid and rd_firstRelfilelocatorSubid to 0. If t
// still counted as new, its reads would see rows committed after the transaction's snapshot.
// 1. Take the snapshot of a REPEATABLE READ transaction.
// 2. Insert a row from another session.
// 3. In the transaction, TRUNCATE the table in a savepoint and roll back to it.
// 4. Check that the transaction does not see the other session's row until it commits.
TEST_F(SkipIntentsMetricTest, RollbackToSavepointRestoresOriginalStorage) {
  constexpr auto kNumRows = 100;
  auto conn = ASSERT_RESULT(Connect());
  auto other_conn = ASSERT_RESULT(Connect());
  ASSERT_OK(conn.Execute("CREATE TABLE t (k INT PRIMARY KEY)"));
  ASSERT_OK(conn.ExecuteFormat("INSERT INTO t SELECT generate_series(1, $0)", kNumRows));

  // Step 1
  ASSERT_OK(conn.Execute("BEGIN ISOLATION LEVEL REPEATABLE READ"));
  ASSERT_EQ(ASSERT_RESULT(conn.FetchRow<PGUint64>("SELECT count(*) FROM t")), kNumRows);

  // Step 2
  ASSERT_OK(other_conn.ExecuteFormat("INSERT INTO t VALUES ($0)", kNumRows + 1));

  // Step 3
  ASSERT_OK(conn.Execute("SAVEPOINT sp"));
  ASSERT_OK(conn.Execute("TRUNCATE t"));
  ASSERT_OK(conn.Execute("ROLLBACK TO SAVEPOINT sp"));

  // Step 4
  ASSERT_EQ(ASSERT_RESULT(conn.FetchRow<PGUint64>("SELECT count(*) FROM t")), kNumRows);
  ASSERT_OK(conn.Execute("COMMIT"));
  ASSERT_EQ(ASSERT_RESULT(conn.FetchRow<PGUint64>("SELECT count(*) FROM t")), kNumRows + 1);
}

// A foreign key check must find a parent row that the same transaction wrote on the fastpath, and
// must not leave a lock that blocks later fastpath writes to that row (#39809).
// 1. Take the transaction's snapshot, then create the parent table and fill it on the fastpath.
// 2. Insert a child row whose check cannot be answered from the foreign key reference cache.
// 3. Delete both rows in the same transaction.
// 4. Check that a child row without a parent is still rejected.
TEST_P(SkipIntentsIsolationTest, ForeignKeyToNewTable) {
  constexpr auto kNumRows = 10;
  auto conn = ASSERT_RESULT(ConnectAtIsolation());
  // Fail instead of hanging if a statement waits for a lock of its own transaction.
  ASSERT_OK(conn.ExecuteFormat("SET statement_timeout = '$0s'", 15 * kTimeMultiplier));
  ASSERT_OK(conn.Execute("CREATE TABLE old_table (k INT)"));

  struct TestCase {
    std::string parent_key;
    std::string before_begin;
    std::string before_child_insert;
  };
  for (const auto& test_case : {
      // An INSERT does not add the row of a unique index to the cache.
      TestCase{"UNIQUE", "", ""},
      // The cache is full.
      TestCase{"PRIMARY KEY", "SET yb_fk_references_cache_limit = 0", ""},
      // ROLLBACK TO clears the cache.
      TestCase{"PRIMARY KEY", "", "SAVEPOINT sp; ROLLBACK TO SAVEPOINT sp"}}) {
    SCOPED_TRACE(Format(
        "$0 $1 $2", test_case.parent_key, test_case.before_begin, test_case.before_child_insert));
    ASSERT_OK(conn.Execute("RESET yb_fk_references_cache_limit"));
    if (!test_case.before_begin.empty()) {
      ASSERT_OK(conn.Execute(test_case.before_begin));
    }

    // Step 1
    ASSERT_OK(conn.Execute("BEGIN"));
    ASSERT_OK(conn.Fetch("SELECT * FROM old_table"));
    ASSERT_OK(conn.ExecuteFormat(
        "CREATE TABLE parent (id INT $0, v INT)", test_case.parent_key));
    const auto writes_before = ASSERT_RESULT(GetSkipIntentsCount());
    ASSERT_OK(conn.ExecuteFormat(
        "INSERT INTO parent SELECT g, g FROM generate_series(1, $0) g", kNumRows));
    ASSERT_GT(ASSERT_RESULT(GetSkipIntentsCount()), writes_before);
    ASSERT_OK(conn.Execute(
        "CREATE TABLE child (id INT PRIMARY KEY, parent_id INT REFERENCES parent (id))"));

    // Step 2
    if (!test_case.before_child_insert.empty()) {
      ASSERT_OK(conn.Execute(test_case.before_child_insert));
    }
    ASSERT_OK(conn.Execute("INSERT INTO child VALUES (1, 5), (2, 6)"));

    // Step 3
    ASSERT_OK(conn.Execute("DELETE FROM child WHERE id = 1"));
    ASSERT_OK(conn.Execute("DELETE FROM parent WHERE id = 5"));

    // Step 4
    const auto status = conn.Execute("INSERT INTO child VALUES (3, 5)");
    ASSERT_NOK(status);
    ASSERT_STR_CONTAINS(status.ToString(), "violates foreign key constraint");
    ASSERT_OK(conn.Execute("ROLLBACK"));
  }
}

// A foreign key check skips the row lock only for a table that is new in the transaction, even when
// it checks rows of other tables in the same batch.
// 1. Create a new parent table in a transaction and fill it on the fastpath.
// 2. Insert a child row that references the new parent table and an existing one.
// 3. Check that the row of the existing table is locked if the check is not deferred.
// 4. Commit and check the child row.
// 5. Reference the new parent table from another transaction and check that its row is locked.
TEST_P(SkipIntentsIsolationTest, ForeignKeyToNewAndExistingTables) {
  auto conn = ASSERT_RESULT(ConnectAtIsolation());
  auto other_conn = ASSERT_RESULT(Connect());
  ASSERT_OK(other_conn.ExecuteFormat("SET statement_timeout = '$0s'", 2 * kTimeMultiplier));

  for (const std::string fk_options : {"", "DEFERRABLE INITIALLY DEFERRED"}) {
    SCOPED_TRACE(fk_options);
    ASSERT_OK(conn.Execute("DROP TABLE IF EXISTS child, new_parent, old_parent"));
    ASSERT_OK(conn.Execute("CREATE TABLE old_parent (id INT PRIMARY KEY)"));
    ASSERT_OK(conn.Execute("INSERT INTO old_parent SELECT generate_series(1, 10)"));

    // Step 1
    ASSERT_OK(conn.Execute("BEGIN"));
    ASSERT_OK(conn.Fetch("SELECT count(*) FROM old_parent"));
    ASSERT_OK(conn.Execute("CREATE TABLE new_parent (id INT UNIQUE)"));
    const auto writes_before = ASSERT_RESULT(GetSkipIntentsCount());
    ASSERT_OK(conn.Execute("INSERT INTO new_parent SELECT generate_series(1, 10)"));
    ASSERT_GT(ASSERT_RESULT(GetSkipIntentsCount()), writes_before);
    ASSERT_OK(conn.ExecuteFormat(
        "CREATE TABLE child (id INT PRIMARY KEY, new_id INT REFERENCES new_parent (id) $0, "
        "old_id INT REFERENCES old_parent (id) $0)", fk_options));

    // Step 2
    ASSERT_OK(conn.Execute("INSERT INTO child VALUES (1, 5, 5)"));

    // Step 3
    if (fk_options.empty()) {
      const auto status = other_conn.Fetch(
          "SELECT * FROM old_parent WHERE id = 5 FOR UPDATE NOWAIT");
      ASSERT_NOK(status);
      ASSERT_STR_CONTAINS(status.status().ToString(), "could not obtain lock");
    }

    // Step 4
    ASSERT_OK(conn.Execute("COMMIT"));
    ASSERT_EQ(ASSERT_RESULT(conn.FetchRow<PGUint64>("SELECT count(*) FROM child")), 1);

    // Step 5
    if (fk_options.empty()) {
      ASSERT_OK(conn.Execute("BEGIN"));
      ASSERT_OK(conn.Execute("INSERT INTO child VALUES (2, 5, 5)"));
      // The check locks the row of the unique index, which only a DELETE conflicts with.
      const auto status = other_conn.Execute("DELETE FROM new_parent WHERE id = 5");
      ASSERT_NOK(status);
      ASSERT_STR_CONTAINS(status.ToString(), "statement timeout");
      ASSERT_OK(conn.Execute("ROLLBACK"));
    }
  }
}

// Locking a row that the same transaction wrote on the fastpath must work after a savepoint, which
// turns the fastpath off for the rest of the transaction (#39809).
// 1. Take the transaction's snapshot, then create a table and fill it on the fastpath.
// 2. Lock rows with every kind of row lock in a savepoint.
// 3. Commit and check the rows.
TEST_P(SkipIntentsIsolationTest, LockRowsOfNewTableInSavepoint) {
  constexpr auto kNumRows = 10;
  auto conn = ASSERT_RESULT(ConnectAtIsolation());
  ASSERT_OK(conn.Execute("CREATE TABLE old_table (k INT)"));

  // Step 1
  ASSERT_OK(conn.Execute("BEGIN"));
  ASSERT_OK(conn.Fetch("SELECT * FROM old_table"));
  ASSERT_OK(conn.Execute("CREATE TABLE t (k INT PRIMARY KEY, v INT)"));
  const auto writes_before = ASSERT_RESULT(GetSkipIntentsCount());
  ASSERT_OK(conn.ExecuteFormat(
      "INSERT INTO t SELECT g, g FROM generate_series(1, $0) g", kNumRows));
  ASSERT_GT(ASSERT_RESULT(GetSkipIntentsCount()), writes_before);

  // Step 2
  ASSERT_OK(conn.Execute("SAVEPOINT sp"));
  for (const std::string lock : {
      "FOR KEY SHARE", "FOR SHARE", "FOR NO KEY UPDATE", "FOR UPDATE", "FOR UPDATE NOWAIT",
      "FOR UPDATE SKIP LOCKED"}) {
    SCOPED_TRACE(lock);
    ASSERT_EQ(ASSERT_RESULT(conn.FetchRow<int32_t>(
        Format("SELECT v FROM t WHERE k = 5 $0", lock))), 5);
  }
  ASSERT_OK(conn.Execute("UPDATE t SET v = -5 WHERE k = 5"));

  // Step 3
  ASSERT_OK(conn.Execute("COMMIT"));
  ASSERT_EQ(ASSERT_RESULT(conn.FetchRow<PGUint64>("SELECT count(*) FROM t")), kNumRows);
  ASSERT_EQ(ASSERT_RESULT(conn.FetchRow<int32_t>("SELECT v FROM t WHERE k = 5")), -5);
}

// With yb_lock_pk_single_rpc, the index scan locks the row instead of a LockRows node. A new table
// needs no lock there either.
// 1. Create a table in a transaction and fill it on the fastpath.
// 2. Check that the plan locks the row in the index scan.
// 3. Lock the row while the fastpath is active, then again in a savepoint.
TEST_P(SkipIntentsIsolationTest, LockRowOfNewTableInIndexScan) {
  const std::string query = "SELECT * FROM t WHERE k = 5 FOR UPDATE";
  auto conn = ASSERT_RESULT(ConnectAtIsolation());
  ASSERT_OK(conn.Execute("SET yb_lock_pk_single_rpc = on"));

  // Step 1
  ASSERT_OK(conn.Execute("BEGIN"));
  ASSERT_OK(conn.Execute("CREATE TABLE t (k INT PRIMARY KEY, v INT)"));
  const auto writes_before = ASSERT_RESULT(GetSkipIntentsCount());
  ASSERT_OK(conn.Execute("INSERT INTO t SELECT g, g FROM generate_series(1, 10) g"));
  ASSERT_GT(ASSERT_RESULT(GetSkipIntentsCount()), writes_before);

  // Step 2
  ASSERT_STR_CONTAINS(
      ASSERT_RESULT(conn.FetchAllAsString("EXPLAIN " + query)), "Locked FOR UPDATE");

  // Step 3
  ASSERT_EQ(ASSERT_RESULT((conn.FetchRow<int32_t, int32_t>(query))), (std::tuple{5, 5}));
  ASSERT_OK(conn.Execute("SAVEPOINT sp"));
  ASSERT_EQ(ASSERT_RESULT((conn.FetchRow<int32_t, int32_t>(query))), (std::tuple{5, 5}));
  ASSERT_OK(conn.Execute("COMMIT"));
}

// Without transactional DDL, other sessions see a table before the transaction that created it
// commits, so its rows still have to be locked.
// 1. Create a table in a transaction.
// 2. Insert a row from another session.
// 3. Lock the row in the first transaction, explicitly or with a foreign key check.
// 4. Check that the other session cannot lock the row until the first transaction ends.
TEST_F(SkipIntentsNoDdlTxnBlockTest, RowsOfNewTableAreLocked) {
  auto conn = ASSERT_RESULT(Connect());
  auto other_conn = ASSERT_RESULT(Connect());

  for (const std::string lock : {
      "SELECT * FROM parent WHERE id = 1 FOR UPDATE", "INSERT INTO child VALUES (1, 1)"}) {
    SCOPED_TRACE(lock);
    ASSERT_OK(conn.Execute("DROP TABLE IF EXISTS child, parent"));
    ASSERT_OK(conn.Execute("CREATE TABLE child (id INT PRIMARY KEY, parent_id INT)"));

    // Step 1
    ASSERT_OK(conn.Execute("BEGIN ISOLATION LEVEL READ COMMITTED"));
    ASSERT_OK(conn.Execute("CREATE TABLE parent (id INT PRIMARY KEY)"));
    ASSERT_OK(conn.Execute(
        "ALTER TABLE child ADD FOREIGN KEY (parent_id) REFERENCES parent (id)"));

    // Step 2
    ASSERT_OK(other_conn.Execute("INSERT INTO parent VALUES (1)"));

    // Step 3
    if (lock.starts_with("SELECT")) {
      ASSERT_EQ(ASSERT_RESULT(conn.FetchRow<int32_t>(lock)), 1);
    } else {
      ASSERT_OK(conn.Execute(lock));
    }

    // Step 4
    ASSERT_OK(other_conn.Execute("BEGIN ISOLATION LEVEL READ COMMITTED"));
    const auto status = other_conn.Fetch(
        "SELECT * FROM parent WHERE id = 1 FOR UPDATE NOWAIT");
    ASSERT_NOK(status);
    ASSERT_STR_CONTAINS(status.status().ToString(), "could not obtain lock");
    ASSERT_OK(other_conn.Execute("ROLLBACK"));
    ASSERT_OK(conn.Execute("ROLLBACK"));
    ASSERT_OK(other_conn.Fetch("SELECT * FROM parent WHERE id = 1 FOR UPDATE NOWAIT"));
  }
}

} // namespace pgwrapper
} // namespace yb
