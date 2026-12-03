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

#include "yb/tserver/mini_tablet_server.h"

#include "yb/util/hdr_histogram.h"
#include "yb/util/logging_test_util.h"
#include "yb/util/metrics.h"
#include "yb/util/scope_exit.h"
#include "yb/util/test_thread_holder.h"
#include "yb/util/tsan_util.h"

#include "yb/yql/pgwrapper/pg_tablet_split_test_base.h"

DECLARE_bool(TEST_pause_perform_with_packed_rows);
DECLARE_bool(ysql_enable_packed_row);
DECLARE_bool(ysql_pack_inserted_value);
DECLARE_uint64(ysql_packed_row_size_limit);
DECLARE_bool(ysql_use_packed_row_v2);

METRIC_DECLARE_histogram(handler_latency_yb_tserver_TabletServerService_Write);

using namespace std::literals;

namespace yb::pgwrapper {

// kNone and kNoneV2 disable packed rows in DocDB, so the tserver writes the columns of the rows
// that pggate packed with V1 and V2 respectively.
YB_DEFINE_ENUM(PackingMode, (kNone)(kNoneV2)(kV1)(kV2));

class PgPackedInsertTest : public PgTabletSplitTestBase,
                           public testing::WithParamInterface<PackingMode>  {
 protected:
  void SetUp() override {
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_pack_inserted_value) = true;
    auto param = GetParam();
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_enable_packed_row) =
        param == PackingMode::kV1 || param == PackingMode::kV2;
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_use_packed_row_v2) =
        param == PackingMode::kNoneV2 || param == PackingMode::kV2;
    PgTabletSplitTestBase::SetUp();
  }

  // Checks that t holds keys [1, num_rows] with value -key. Point lookups find a row only in the
  // tablet its key belongs to.
  static void CheckRows(PGConn& conn, int num_rows) {
    ASSERT_EQ(ASSERT_RESULT(conn.FetchRow<int64_t>("SELECT COUNT(*) FROM t")), num_rows);
    for (int key = 1; key <= num_rows; ++key) {
      ASSERT_EQ(
          ASSERT_RESULT(conn.FetchRow<int32_t>(Format("SELECT value FROM t WHERE key = $0", key))),
          -key);
    }
  }
};

TEST_P(PgPackedInsertTest, Simple) {
  auto conn = ASSERT_RESULT(Connect());
  ASSERT_OK(conn.Execute(
      "CREATE TABLE t (key INT PRIMARY KEY, ivalue INT, tvalue TEXT) SPLIT INTO 1 TABLETS"));

  ASSERT_OK(conn.Execute(
      "INSERT INTO t VALUES (1, -1, 'one'), (2, -2, NULL), (3, -3, 'three')"));

  auto rows = ASSERT_RESULT(conn.FetchAllAsString("SELECT * FROM t ORDER BY key"));
  ASSERT_EQ(rows, "1, -1, one; 2, -2, NULL; 3, -3, three");
}

TEST_P(PgPackedInsertTest, Types) {
  auto conn = ASSERT_RESULT(Connect());
  ASSERT_OK(conn.Execute(
      "CREATE TABLE t (key INT PRIMARY KEY, i2 SMALLINT, i8 BIGINT, f4 REAL, f8 DOUBLE PRECISION, "
      "b BOOL, n NUMERIC, ts TIMESTAMP, ba BYTEA, t TEXT) SPLIT INTO 1 TABLETS"));
  ASSERT_OK(conn.Execute(
      "INSERT INTO t VALUES "
      "(1, -2, 3000000000, 1.5, -2.25, true, 12.345, '2026-01-02 03:04:05', '\\x0102', 'one'), "
      "(2, NULL, NULL, NULL, NULL, false, NULL, NULL, NULL, NULL)"));
  ASSERT_EQ(
      ASSERT_RESULT(conn.FetchAllAsString(
          "SELECT key, i2, i8, f4, f8, b::TEXT, n::TEXT, ts::TEXT, ba::TEXT, t "
          "FROM t ORDER BY key")),
      "1, -2, 3000000000, 1.5, -2.25, true, 12.345, 2026-01-02 03:04:05, \\x0102, one; "
      "2, NULL, NULL, NULL, NULL, false, NULL, NULL, NULL, NULL");
}

// A row over the packed row size limit is written partly or fully column by column.
TEST_P(PgPackedInsertTest, LargeRow) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_packed_row_size_limit) = 64;
  auto conn = ASSERT_RESULT(Connect());
  ASSERT_OK(conn.Execute(
      "CREATE TABLE t (key INT PRIMARY KEY, ivalue INT, tvalue TEXT) SPLIT INTO 1 TABLETS"));
  ASSERT_OK(conn.Execute(
      "INSERT INTO t VALUES (1, -1, repeat('a', 100)), (2, NULL, repeat('b', 10))"));
  ASSERT_EQ(
      ASSERT_RESULT(conn.FetchAllAsString(
          "SELECT key, ivalue, length(tvalue), left(tvalue, 1) FROM t ORDER BY key")),
      "1, -1, 100, a; 2, NULL, 10, b");
}

// A value column with a non-C collation is stored without a collation sort key, as is.
TEST_P(PgPackedInsertTest, NonCCollation) {
  auto conn = ASSERT_RESULT(Connect());
  ASSERT_OK(conn.Execute(
      "CREATE TABLE t (key INT PRIMARY KEY, value TEXT COLLATE \"en-US-x-icu\") "
      "SPLIT INTO 1 TABLETS"));
  ASSERT_OK(conn.Execute("INSERT INTO t VALUES (1, 'b'), (2, 'A'), (3, 'a')"));
  ASSERT_EQ(
      ASSERT_RESULT(conn.FetchAllAsString("SELECT key, value FROM t ORDER BY value, key")),
      "3, a; 2, A; 1, b");
}

TEST_P(PgPackedInsertTest, HashTablets) {
  constexpr int kNumRows = 500;
  auto conn = ASSERT_RESULT(Connect());
  ASSERT_OK(conn.Execute("CREATE TABLE t (key INT PRIMARY KEY, value INT) SPLIT INTO 4 TABLETS"));
  // A small batch size makes a statement send its rows in several blocks.
  ASSERT_OK(conn.Execute("SET ysql_session_max_batch_size = 64"));
  ASSERT_OK(conn.ExecuteFormat(
      "INSERT INTO t SELECT i, -i FROM generate_series(1, $0) AS i", kNumRows));
  ASSERT_NO_FATALS(CheckRows(conn, kNumRows));
}

TEST_P(PgPackedInsertTest, RangeTablets) {
  constexpr int kNumRows = 300;
  auto conn = ASSERT_RESULT(Connect());
  ASSERT_OK(conn.Execute(
      "CREATE TABLE t (key INT, value INT, PRIMARY KEY (key ASC)) "
      "SPLIT AT VALUES ((100), (200))"));
  ASSERT_OK(conn.ExecuteFormat(
      "INSERT INTO t SELECT i, -i FROM generate_series(1, $0) AS i", kNumRows));
  ASSERT_NO_FATALS(CheckRows(conn, kNumRows));
}

// A part of a split insert that fails in one tablet fails the whole statement.
TEST_P(PgPackedInsertTest, DuplicateKeyInOneTablet) {
  constexpr int kNumRows = 500;
  constexpr int kExistingKey = 400;
  auto conn = ASSERT_RESULT(Connect());
  ASSERT_OK(conn.Execute(
      "CREATE TABLE t (key INT, value INT, PRIMARY KEY (key ASC)) SPLIT AT VALUES ((200))"));
  ASSERT_OK(conn.ExecuteFormat("INSERT INTO t VALUES ($0, $1)", kExistingKey, -kExistingKey));
  auto status = conn.ExecuteFormat(
      "INSERT INTO t SELECT i, -i FROM generate_series(1, $0) AS i", kNumRows);
  ASSERT_NOK(status);
  ASSERT_STR_CONTAINS(status.ToString(), "duplicate key value violates unique constraint");
  ASSERT_EQ(ASSERT_RESULT(conn.FetchRow<int64_t>("SELECT COUNT(*) FROM t")), 1);
}

TEST_P(PgPackedInsertTest, Copy) {
  constexpr int kNumRows = 500;
  auto conn = ASSERT_RESULT(Connect());
  ASSERT_OK(conn.Execute("CREATE TABLE t (key INT PRIMARY KEY, value INT) SPLIT INTO 4 TABLETS"));
  ASSERT_OK(conn.Execute("SET ysql_session_max_batch_size = 64"));
  ASSERT_OK(conn.CopyFromStdin("t", [](PGConn::RowMaker<int32_t, int32_t>& row) {
    for (int key = 1; key <= kNumRows; ++key) {
      row(key, -key);
    }
  }));
  ASSERT_NO_FATALS(CheckRows(conn, kNumRows));
}

// COPY that commits every few rows sends each batch with its own block.
TEST_P(PgPackedInsertTest, CopyBatches) {
  constexpr int kNumRows = 500;
  auto conn = ASSERT_RESULT(Connect());
  ASSERT_OK(conn.Execute("CREATE TABLE t (key INT PRIMARY KEY, value INT) SPLIT INTO 4 TABLETS"));
  ASSERT_OK(conn.Execute("SET ysql_session_max_batch_size = 64"));
  ASSERT_OK(conn.CopyFromStdin(
      "t",
      [](PGConn::RowMaker<int32_t, int32_t>& row) {
        for (int key = 1; key <= kNumRows; ++key) {
          row(key, -key);
        }
      },
      {.rows_per_txn = 100}));
  ASSERT_NO_FATALS(CheckRows(conn, kNumRows));
}

// The non-transactional COPY fast path for colocated tables commits each batch on its own, so a
// failed COPY must not leave a row without its index entry or vice versa.
TEST_P(PgPackedInsertTest, ColocatedCopyFailure) {
  constexpr int kBatchSize = 64;
  constexpr int kBadRow = 100;
  auto conn = ASSERT_RESULT(Connect());
  ASSERT_OK(conn.Execute("CREATE DATABASE colocated_db WITH COLOCATION = TRUE"));
  conn = ASSERT_RESULT(ConnectToDB("colocated_db"));
  ASSERT_OK(conn.Execute("CREATE TABLE t (key INT PRIMARY KEY, value INT CHECK (value < 0))"));
  ASSERT_OK(conn.Execute("CREATE INDEX t_value_idx ON t (value)"));
  ASSERT_OK(conn.Execute("SET yb_fast_path_for_colocated_copy = true"));
  ASSERT_OK(conn.ExecuteFormat("SET ysql_session_max_batch_size = $0", kBatchSize));
  ASSERT_NOK(conn.CopyFromStdin("t", [](PGConn::RowMaker<int32_t, int32_t>& row) {
    for (int key = 1; key <= kBadRow; ++key) {
      row(key, key == kBadRow ? key : -key);
    }
  }));
  ASSERT_OK(conn.Fetch("SELECT yb_index_check('t_value_idx'::regclass)"));
}

// A key repeated within one statement fails as a duplicate key.
TEST_P(PgPackedInsertTest, DuplicateKeys) {
  constexpr auto kDuplicateKeyError = "duplicate key value violates unique constraint";
  auto conn = ASSERT_RESULT(Connect());
  ASSERT_OK(conn.Execute("CREATE TABLE t (key INT PRIMARY KEY, value INT) SPLIT INTO 2 TABLETS"));
  auto status = conn.Execute("INSERT INTO t SELECT i % 5, -i FROM generate_series(1, 10) AS i");
  ASSERT_NOK(status);
  ASSERT_STR_CONTAINS(status.ToString(), kDuplicateKeyError);
  status = conn.CopyFromStdin("t", [](PGConn::RowMaker<int32_t, int32_t>& row) {
    for (int i = 1; i <= 10; ++i) {
      row(i % 5, -i);
    }
  });
  ASSERT_NOK(status);
  ASSERT_STR_CONTAINS(status.ToString(), kDuplicateKeyError);
  ASSERT_NO_FATALS(CheckRows(conn, 0));
}

// A volatile default sees the rows that the statement inserted before it.
TEST_P(PgPackedInsertTest, VolatileDefault) {
  constexpr int kNumRows = 100;
  auto conn = ASSERT_RESULT(Connect());
  ASSERT_OK(conn.Execute("CREATE TABLE t (key INT PRIMARY KEY, value INT)"));
  ASSERT_OK(conn.Execute(
      "CREATE FUNCTION rows_in_t() RETURNS INT LANGUAGE SQL VOLATILE "
      "AS 'SELECT COUNT(*)::INT FROM t'"));
  ASSERT_OK(conn.Execute("ALTER TABLE t ALTER COLUMN value SET DEFAULT rows_in_t()"));
  const auto num_matching_rows = "SELECT COUNT(*) FROM t WHERE value = key - 1";

  ASSERT_OK(conn.ExecuteFormat("COPY t (key) FROM PROGRAM 'seq 1 $0'", kNumRows));
  ASSERT_EQ(ASSERT_RESULT(conn.FetchRow<int64_t>(num_matching_rows)), kNumRows);

  ASSERT_OK(conn.ExecuteFormat(
      "INSERT INTO t (key) SELECT i FROM generate_series($0, $1) AS i",
      kNumRows + 1, 2 * kNumRows));
  ASSERT_EQ(ASSERT_RESULT(conn.FetchRow<int64_t>(num_matching_rows)), 2 * kNumRows);
}

// A foreign key to the same table finds the parents that the statement inserted before, also when
// the reference cache reads them. Root rows with no parent make it read parents that are still
// pending in the block.
TEST_P(PgPackedInsertTest, SelfReferencingForeignKey) {
  constexpr int kNumRows = 500;
  constexpr int kNumRoots = 32;
  auto conn = ASSERT_RESULT(Connect());
  ASSERT_OK(conn.Execute(
      "CREATE TABLE t (key INT PRIMARY KEY, parent INT REFERENCES t(key)) SPLIT INTO 2 TABLETS"));
  ASSERT_OK(conn.Execute("SET ysql_session_max_batch_size = 64"));
  // A full reference cache does not take the inserted rows, so their keys are read.
  ASSERT_OK(conn.Execute("SET yb_fk_references_cache_limit = 1"));
  ASSERT_OK(conn.ExecuteFormat(
      "INSERT INTO t SELECT i, CASE WHEN i > $0 THEN i - 1 END FROM generate_series(1, $1) AS i",
      kNumRoots, kNumRows));
  ASSERT_OK(conn.CopyFromStdin("t", [](PGConn::RowMaker<int32_t, int32_t>& row) {
    for (int key = kNumRows + 1; key <= 2 * kNumRows; ++key) {
      row(key, key - kNumRows <= kNumRoots ? 1 : key - 1);
    }
  }));
  ASSERT_EQ(ASSERT_RESULT(conn.FetchRow<int64_t>("SELECT COUNT(*) FROM t")), 2 * kNumRows);
}

// Rows that a block holds are not sent under a subtransaction that a volatile default rolls back.
TEST_P(PgPackedInsertTest, VolatileDefaultSubtransaction) {
  constexpr int kNumRows = 100;
  auto conn = ASSERT_RESULT(Connect());
  ASSERT_OK(conn.Execute("CREATE TABLE t (key INT PRIMARY KEY, value INT)"));
  ASSERT_OK(conn.Execute(
      "CREATE FUNCTION rollback_after_read() RETURNS INT LANGUAGE plpgsql VOLATILE AS $$ "
      "DECLARE n INT; "
      "BEGIN "
      "  SELECT COUNT(*) INTO n FROM t; "
      "  RAISE EXCEPTION 'rollback'; "
      "EXCEPTION WHEN others THEN "
      "  RETURN -1; "
      "END $$"));
  ASSERT_OK(conn.Execute("ALTER TABLE t ALTER COLUMN value SET DEFAULT rollback_after_read()"));
  ASSERT_OK(conn.ExecuteFormat(
      "INSERT INTO t (key) SELECT i FROM generate_series(1, $0) AS i", kNumRows));
  ASSERT_OK(conn.ExecuteFormat(
      "COPY t (key) FROM PROGRAM 'seq $0 $1'", kNumRows + 1, 2 * kNumRows));
  ASSERT_EQ(ASSERT_RESULT(conn.FetchRow<int64_t>("SELECT COUNT(*) FROM t")), 2 * kNumRows);
}

// A volatile default that writes the table runs after the rows that the statement inserted before.
TEST_P(PgPackedInsertTest, VolatileDefaultWrite) {
  constexpr int kNumRows = 10;
  auto conn = ASSERT_RESULT(Connect());
  ASSERT_OK(conn.Execute("CREATE TABLE t (key INT PRIMARY KEY, value INT)"));
  ASSERT_OK(conn.Execute(
      "CREATE FUNCTION delete_first() RETURNS INT LANGUAGE SQL VOLATILE "
      "AS 'DELETE FROM t WHERE key = 1; SELECT 0'"));
  ASSERT_OK(conn.Execute("ALTER TABLE t ALTER COLUMN value SET DEFAULT delete_first()"));
  ASSERT_OK(conn.ExecuteFormat(
      "INSERT INTO t (key) SELECT i FROM generate_series(1, $0) AS i", kNumRows));
  ASSERT_EQ(ASSERT_RESULT(conn.FetchRow<int64_t>("SELECT COUNT(*) FROM t")), kNumRows - 1);
}

// Explicit row locks on the table do not send the rows of a block from inside their flush.
TEST_P(PgPackedInsertTest, InsertSelectForUpdate) {
  constexpr int kNumRows = 3000;
  auto conn = ASSERT_RESULT(Connect());
  ASSERT_OK(conn.Execute("CREATE TABLE t (key INT PRIMARY KEY, value INT) SPLIT INTO 2 TABLETS"));
  ASSERT_OK(conn.ExecuteFormat(
      "INSERT INTO t SELECT i, -i FROM generate_series(1, $0) AS i", kNumRows));
  ASSERT_OK(conn.Execute("BEGIN"));
  ASSERT_OK(conn.ExecuteFormat(
      "INSERT INTO t SELECT key + $0, value - $0 FROM t FOR UPDATE", kNumRows));
  ASSERT_OK(conn.Execute("COMMIT"));
  ASSERT_NO_FATALS(CheckRows(conn, 2 * kNumRows));
  // SKIP LOCKED reads the locked rows without the request collector.
  ASSERT_OK(conn.Execute("BEGIN"));
  ASSERT_OK(conn.ExecuteFormat(
      "INSERT INTO t SELECT key + $0, value - $0 FROM t FOR UPDATE SKIP LOCKED", 2 * kNumRows));
  ASSERT_OK(conn.Execute("COMMIT"));
  ASSERT_NO_FATALS(CheckRows(conn, 4 * kNumRows));
}

// Statements that do not insert rows as blocks still insert them correctly.
TEST_P(PgPackedInsertTest, RowByRowCases) {
  auto conn = ASSERT_RESULT(Connect());
  ASSERT_OK(conn.Execute("CREATE TABLE t (key INT PRIMARY KEY, value INT) SPLIT INTO 2 TABLETS"));
  ASSERT_EQ(
      ASSERT_RESULT(conn.FetchAllAsString(
          "INSERT INTO t VALUES (1, -1), (2, -2) RETURNING key")),
      "1; 2");
  ASSERT_OK(conn.Execute(
      "INSERT INTO t VALUES (2, 0), (3, -3), (4, -4) ON CONFLICT DO NOTHING"));

  ASSERT_OK(conn.Execute(
      "CREATE TABLE p (key INT, value INT, PRIMARY KEY (key ASC)) PARTITION BY RANGE (key)"));
  ASSERT_OK(conn.Execute("CREATE TABLE p1 PARTITION OF p FOR VALUES FROM (1) TO (3)"));
  ASSERT_OK(conn.Execute("CREATE TABLE p2 PARTITION OF p FOR VALUES FROM (3) TO (10)"));
  ASSERT_OK(conn.Execute("INSERT INTO p SELECT i, -i FROM generate_series(1, 4) AS i"));
  ASSERT_OK(conn.Execute("INSERT INTO t SELECT key + 4, value - 4 FROM p"));

  ASSERT_NO_FATALS(CheckRows(conn, 8));
  ASSERT_EQ(ASSERT_RESULT(conn.FetchAllAsString("SELECT * FROM p2 ORDER BY key")), "3, -3; 4, -4");
}

// The tablet is split after pggate sent the rows, but before the tserver routed them.
TEST_P(PgPackedInsertTest, SplitDuringInsert) {
  constexpr int kNumRows = 500;
  auto conn = ASSERT_RESULT(Connect());
  ASSERT_OK(conn.Execute("CREATE TABLE t (key INT PRIMARY KEY, value INT) SPLIT INTO 1 TABLETS"));
  const auto table_id = ASSERT_RESULT(GetTableIDFromTableName("t"));
  // Data to split the tablet by.
  ASSERT_OK(conn.ExecuteFormat(
      "INSERT INTO t SELECT i, -i FROM generate_series($0, $1) AS i", kNumRows + 1, 2 * kNumRows));
  ASSERT_OK(cluster_->FlushTablets());

  {
    auto insert_conn = ASSERT_RESULT(Connect());
    StringWaiterLogSink pause_waiter("Pausing due to flag TEST_pause_perform_with_packed_rows");
    TestThreadHolder threads;
    // Declared after threads, so the insert is resumed before they are joined.
    auto resume_on_exit = ScopeExit([] {
      ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_pause_perform_with_packed_rows) = false;
    });
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_pause_perform_with_packed_rows) = true;
    threads.AddThreadFunctor([&insert_conn, num_rows = kNumRows] {
      ASSERT_OK(insert_conn.ExecuteFormat(
          "INSERT INTO t SELECT i, -i FROM generate_series(1, $0) AS i", num_rows));
    });
    ASSERT_OK(pause_waiter.WaitFor(60s * kTimeMultiplier));
    ASSERT_OK(SplitSingleTabletAndWaitForActiveChildTablets(table_id));
  }

  ASSERT_NO_FATALS(CheckRows(conn, 2 * kNumRows));
}

// Compares bulk load with and without packing inserted rows. Disabled by default: not a
// correctness test, and slow.
class PgPackedInsertBenchmark : public PgMiniTestBase, public testing::WithParamInterface<bool> {
 protected:
  void SetUp() override {
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_pack_inserted_value) = GetParam();
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_use_packed_row_v2) = true;
    PgMiniTestBase::SetUp();
  }

  size_t NumTabletServers() override {
    return 1;
  }

  // Sum of Write handler latencies over all tservers.
  uint64_t TServerWriteMicros() {
    uint64_t result = 0;
    for (size_t i = 0; i != cluster_->num_tablet_servers(); ++i) {
      result += cluster_->mini_tablet_server(i)->metric_entity().FindOrCreateMetric<Histogram>(
          &METRIC_handler_latency_yb_tserver_TabletServerService_Write)->underlying()->TotalSum();
    }
    return result;
  }

  void RunBulkLoad(bool non_txn);

  template <class Workload>
  void Measure(
      const std::string& name, int tablets, int rows, bool non_txn, const Workload& workload) {
    auto conn = ASSERT_RESULT(Connect());
    if (non_txn) {
      ASSERT_OK(conn.Execute("SET yb_disable_transactional_writes = true"));
    }
    ASSERT_OK(conn.ExecuteFormat(
        "CREATE TABLE t_$0_$1 (k INT PRIMARY KEY, v1 INT, v2 INT, v3 INT, v4 INT, v5 INT, "
        "v6 INT, v7 INT, v8 INT, v9 INT, v10 INT) SPLIT INTO $1 TABLETS", name, tablets));
    auto tserver_start = TServerWriteMicros();
    auto start = MonoTime::Now();
    ASSERT_NO_FATALS(workload(conn, Format("t_$0_$1", name, tablets)));
    auto time = MonoTime::Now() - start;
    auto tserver_time = MonoDelta::FromMicroseconds(TServerWriteMicros() - tserver_start);
    ASSERT_EQ(
        ASSERT_RESULT(conn.FetchRow<int64_t>(
            Format("SELECT COUNT(*) FROM t_$0_$1", name, tablets))),
        rows);
    LOG(INFO) << "BENCH tservers=" << cluster_->num_tablet_servers() << " packed=" << GetParam()
              << " non_txn=" << non_txn << " workload=" << name << " tablets=" << tablets
              << " rows=" << rows << " time_ms=" << time.ToMilliseconds()
              << " tserver_write_ms=" << tserver_time.ToMilliseconds();
  }
};

constexpr int kBenchRows = RegularBuildVsDebugVsSanitizers(1000000, 20000, 5000);
constexpr int kBenchStatementRows = 10000;

void PgPackedInsertBenchmark::RunBulkLoad(bool non_txn) {
  for (int tablets : {1, 8}) {
    ASSERT_NO_FATALS(Measure(
        "insert", tablets, kBenchRows, non_txn, [](PGConn& conn, const std::string& t) {
      for (int first = 1; first <= kBenchRows; first += kBenchStatementRows) {
        ASSERT_OK(conn.ExecuteFormat(
            "INSERT INTO $0 SELECT i, i, i, i, i, i, i, i, i, i, i "
            "FROM generate_series($1, $2) AS i",
            t, first, std::min(kBenchRows, first + kBenchStatementRows - 1)));
      }
    }));
    ASSERT_NO_FATALS(Measure(
        "copy", tablets, kBenchRows, non_txn, [](PGConn& conn, const std::string& t) {
      ASSERT_OK(conn.CopyFromStdin(
          t,
          [](PGConn::RowMaker<int32_t, int32_t, int32_t, int32_t, int32_t, int32_t, int32_t,
                              int32_t, int32_t, int32_t, int32_t>& row) {
            for (int i = 1; i <= kBenchRows; ++i) {
              row(i, i, i, i, i, i, i, i, i, i, i);
            }
          }));
    }));
  }
}

TEST_P(PgPackedInsertBenchmark, DISABLED_BulkLoad) {
  RunBulkLoad(/* non_txn= */ false);
}

TEST_P(PgPackedInsertBenchmark, DISABLED_BulkLoadNonTxn) {
  RunBulkLoad(/* non_txn= */ true);
}

INSTANTIATE_TEST_SUITE_P(Packed, PgPackedInsertBenchmark, ::testing::Bool());

// Same with 3 tservers, i.e. replication factor 3.
class PgPackedInsertRF3Benchmark : public PgPackedInsertBenchmark {
 protected:
  size_t NumTabletServers() override {
    return 3;
  }
};

TEST_P(PgPackedInsertRF3Benchmark, DISABLED_BulkLoad) {
  RunBulkLoad(/* non_txn= */ false);
}

TEST_P(PgPackedInsertRF3Benchmark, DISABLED_BulkLoadNonTxn) {
  RunBulkLoad(/* non_txn= */ true);
}

INSTANTIATE_TEST_SUITE_P(Packed, PgPackedInsertRF3Benchmark, ::testing::Bool());

std::string PackingModeToString(const testing::TestParamInfo<PackingMode>& param_info) {
  return AsString(param_info.param);
}

INSTANTIATE_TEST_SUITE_P(
    PackingMode, PgPackedInsertTest, ::testing::ValuesIn(kPackingModeArray),
    PackingModeToString);

}  // namespace yb::pgwrapper
