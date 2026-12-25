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

// Tests of the statements that can and can't have the yb_bloom_filter_prefix_columns storage
// parameter, and of the value that they store. See pg_bloom_filter_prefix-test.cc for reads and
// bloom filters.

#include <optional>
#include <set>
#include <string>
#include <vector>

#include "yb/client/table_info.h"

#include "yb/common/pgsql_error.h"

#include "yb/gutil/strings/join.h"

#include "yb/master/master_client.pb.h"
#include "yb/master/master_ddl.pb.h"

#include "yb/tablet/tablet_metadata.h"
#include "yb/tablet/tablet_peer.h"

#include "yb/util/backoff_waiter.h"
#include "yb/util/flags.h"
#include "yb/util/string_util.h"
#include "yb/util/strongly_typed_bool.h"
#include "yb/util/test_macros.h"
#include "yb/util/yb_pg_errcodes.h"

#include "yb/yql/pgwrapper/libpq_utils.h"
#include "yb/yql/pgwrapper/pg_bloom_filter_prefix_test_util.h"

using namespace std::literals;

namespace yb::pgwrapper {

namespace {

constexpr auto kFlag = "ysql_yb_enable_prefix_columns_bloom_filter";
constexpr auto kSetting = "yb_enable_prefix_columns_bloom_filter";
constexpr auto kParam = "yb_bloom_filter_prefix_columns";

Status WaitForSetting(PGConn* conn, const std::string& expected) {
  return WaitFor(
      [conn, &expected]() -> Result<bool> {
        return VERIFY_RESULT(conn->FetchRow<std::string>(Format("SHOW $0", kSetting))) == expected;
      },
      30s * kTimeMultiplier, Format("$0 = $1", kSetting, expected));
}

bool Contains(const std::string& text, const std::string& part) {
  return text.find(part) != std::string::npos;
}

// Excludes the text of the statement, because it can have the same names as the error.
std::string ErrorText(const Status& s) {
  auto text = s.ToString();
  static const std::string kMessage = "message: ";
  auto pos = text.find(kMessage);
  if (pos != std::string::npos) {
    text = text.substr(pos + kMessage.size());
  }
  pos = text.find(" (aux msg ");
  if (pos != std::string::npos) {
    text = text.substr(0, pos);
  }
  std::string result;
  bool skip_caret = false;
  for (const auto& line : StringSplit(text, '\n')) {
    if (line.starts_with("LINE ")) {
      skip_caret = true;
      continue;
    }
    if (skip_caret) {
      skip_caret = false;
      continue;
    }
    result += line;
    result += '\n';
  }
  return result;
}

// kSkipped - the statement does nothing, because of its IF EXISTS or IF NOT EXISTS.
// kFeatureDisabled - an error, because the feature is disabled.
// kUnsupportedForm - an error, because this statement can't have the parameter.
enum class Outcome { kOk, kSkipped, kFeatureDisabled, kUnsupportedForm };

Status CheckOutcome(const Status& s, Outcome expected) {
  if (expected == Outcome::kOk || expected == Outcome::kSkipped) {
    return s;
  }
  const auto text = ErrorText(s);
  // Only the error about the disabled feature should name the flag, so users know how to enable the
  // feature. For other errors the flag doesn't help.
  const bool names_flag = Contains(text, kFlag) || Contains(text, kSetting);
  SCHECK(!s.ok() && PgsqlError(s) == YBPgErrorCode::YB_PG_FEATURE_NOT_SUPPORTED &&
             Contains(text, kParam) &&
             Contains(text, "disabled") == (expected == Outcome::kFeatureDisabled) &&
             names_flag == (expected == Outcome::kFeatureDisabled),
         IllegalState, Format("Wrong outcome: $0", s));
  return Status::OK();
}

} // namespace

YB_STRONGLY_TYPED_BOOL(WithVersions);

class PgBloomFilterPrefixDdlTest : public PgBloomFilterPrefixTest {
 protected:
  void SetUp() override {
    PgBloomFilterPrefixTest::SetUp();
    CollectNotices(conn_.get());
  }

  void CollectNotices(PGConn* conn) {
    conn->SetNoticeProcessor(
        [](void* arg, const char* message) {
          static_cast<std::vector<std::string>*>(arg)->push_back(message);
        },
        &notices_);
  }

  // The notices that name the parameter.
  std::vector<std::string> ParamNotices() const {
    std::vector<std::string> result;
    for (const auto& notice : notices_) {
      if (Contains(notice, kParam)) {
        result.push_back(notice);
      }
    }
    return result;
  }

  // The key index's pg_class.reloptions, or "none" for a table without a key or without options.
  Result<std::string> KeyReloptions(PGConn* conn, const std::string& table) {
    auto rows = VERIFY_RESULT(conn->FetchRows<std::string>(Format(
        "SELECT COALESCE(c.reloptions::text, 'none') FROM pg_index i "
        "JOIN pg_class c ON c.oid = i.indexrelid "
        "WHERE i.indrelid = '$0'::regclass AND i.indisprimary", table)));
    return rows.empty() ? std::string("none") : rows.front();
  }

  // The value in the schema of each of the table's tablets, "none" where it has none.
  Result<std::set<std::string>> TabletValues(const std::string& table) {
    std::set<std::string> result;
    for (const auto& peer : VERIFY_RESULT(Peers(table))) {
      const auto& value =
          peer->tablet_metadata()->schema()->table_properties().bloom_filter_prefix_columns();
      result.insert(value ? std::to_string(*value) : "none");
    }
    return result;
  }

  Status CheckValue(const std::string& table, std::optional<int> value) {
    const auto expected_key = value ? Format("{$0=$1}", kParam, *value) : "none";
    SCHECK_EQ(VERIFY_RESULT(KeyReloptions(conn_.get(), table)), expected_key, IllegalState, table);
    const auto table_options = VERIFY_RESULT(conn_->FetchRow<std::string>(Format(
        "SELECT COALESCE(reloptions::text, 'none') FROM pg_class WHERE oid = '$0'::regclass",
        table)));
    SCHECK(!Contains(table_options, kParam), IllegalState,
           Format("$0: table options $1", table, table_options));
    SCHECK_EQ(VERIFY_RESULT(TabletValues(table)),
              (std::set<std::string>{value ? std::to_string(*value) : "none"}),
              IllegalState, table);
    return Status::OK();
  }

  // Runs a statement that should fail with this SQLSTATE and an error that has the parameter's name
  // and the text.
  Status CheckError(PGConn* conn, const std::string& statement, YBPgErrorCode code,
                    const std::string& text) {
    const auto s = conn->Execute(statement);
    SCHECK(!s.ok(), IllegalState, Format("Expected an error: $0", statement));
    const auto error = ErrorText(s);
    SCHECK(PgsqlError(s) == code && Contains(error, kParam) && Contains(error, text), IllegalState,
           Format("$0: $1", statement, error));
    return Status::OK();
  }

  // A rejected CREATE TABLE leaves no catalog row and no DocDB table.
  Status CheckNothingLeft(const std::string& table) {
    SCHECK_EQ(VERIFY_RESULT(conn_->FetchRow<PGUint64>(Format(
                  "SELECT COUNT(*) FROM pg_class WHERE relname = '$0'", table))), 0,
              IllegalState, table);
    for (const auto& name : VERIFY_RESULT(client_->ListTables(table, /* exclude_ysql= */ false))) {
      SCHECK_NE(name.table_name(), table, IllegalState, "DocDB table left");
    }
    return Status::OK();
  }

  // Also waits until conn sees the new value.
  Status SetSetting(bool on, PGConn* conn) {
    RETURN_NOT_OK(SET_FLAG(ysql_yb_enable_prefix_columns_bloom_filter, on));
    return WaitForSetting(conn, on ? "on" : "off");
  }

  // We use this to check that a rejected statement doesn't change anything.
  Result<std::string> State(WithVersions with_versions) {
    auto pg = VERIFY_RESULT(conn_->FetchRow<std::string>(
        "SELECT COALESCE(string_agg(c.relname || ' ' || c.relkind::text || ' ' || "
        "COALESCE(c.reloptions::text, '-') || ' ' || COALESCE((SELECT string_agg(attname, ',' "
        "ORDER BY attnum) FROM pg_attribute WHERE attrelid = c.oid AND attnum > 0 AND NOT "
        "attisdropped), ''), E'\n' ORDER BY c.relname), '') FROM pg_class c "
        "WHERE c.relnamespace = 'public'::regnamespace"));
    auto invalid = VERIFY_RESULT(conn_->FetchRow<int64_t>(
        "SELECT count(*) FROM pg_index WHERE NOT indisvalid"));
    auto tablegroups = VERIFY_RESULT(conn_->FetchRow<int64_t>(
        "SELECT count(*) FROM pg_yb_tablegroup"));
    std::vector<std::string> docdb;
    auto tables = VERIFY_RESULT(client_->ListTables("" /* filter */, std::string("yugabyte")));
    for (const auto& table : tables.tables()) {
      if (table.relation_type() == master::SYSTEM_TABLE_RELATION || table.hidden() ||
          table.state() != master::SysTablesEntryPB::RUNNING) {
        continue;
      }
      auto info = VERIFY_RESULT(client_->GetYBTableInfoById(table.id(), false));
      const auto& value = info.schema.table_properties().bloom_filter_prefix_columns();
      std::vector<std::string> columns;
      for (const auto& column : info.schema.columns()) {
        columns.push_back(column.name());
      }
      docdb.push_back(Format("$0 v$1 $2 $3", table.name(),
                             with_versions ? std::to_string(info.schema.version()) : "",
                             value ? std::to_string(*value) : "-", JoinStrings(columns, ",")));
    }
    std::sort(docdb.begin(), docdb.end());
    return Format("$0\ninvalid indexes: $1\ntablegroups: $2\n$3", pg, invalid, tablegroups,
                  JoinStrings(docdb, "\n"));
  }

  // Runs each statement with the setting off and on. "$0" stands for the parameter. Each statement
  // with kOk creates table c with the value 1.
  void CheckStatements(Outcome with_setting_on, const std::vector<std::string>& statements) {
    for (bool on : {false, true}) {
      ASSERT_OK(SetSetting(on, conn_.get()));
      const auto expected = on || with_setting_on == Outcome::kSkipped
          ? with_setting_on : Outcome::kFeatureDisabled;
      for (const auto& format : statements) {
        const auto statement = Format(format, kParam);
        SCOPED_TRACE(Format("setting $0: $1", on ? "on" : "off", statement));
        // The check on ADD COLUMN runs after earlier commands of the statement, and the rollback of
        // these gives a new DocDB schema version.
        const WithVersions with_versions(
            expected == Outcome::kSkipped || !Contains(statement, "ADD COLUMN"));
        const auto before = ASSERT_RESULT(State(with_versions));
        notices_.clear();
        // EXPLAIN returns rows.
        EXPECT_OK(CheckOutcome(
            statement.starts_with("EXPLAIN") ? ResultToStatus(conn_->Fetch(statement))
                                             : conn_->Execute(statement), expected));
        if (expected == Outcome::kOk) {
          EXPECT_OK(CheckValue("c", 1));
          EXPECT_OK(conn_->Execute("DROP TABLE IF EXISTS c"));
          continue;
        }
        if (expected == Outcome::kSkipped) {
          EXPECT_STR_CONTAINS(AsString(notices_), "skipping");
        }
        // DocDB can roll the DDL back after the statement has failed.
        std::string after;
        WARN_NOT_OK(WaitFor([&]() -> Result<bool> {
          after = VERIFY_RESULT(State(with_versions));
          return after == before;
        }, 30s * kTimeMultiplier, "DDL rolled back"), statement);
        EXPECT_EQ(after, before);
      }
    }
  }

  // The objects that the statements name.
  Status CreateObjects() {
    for (const auto& statement : std::vector<std::string>{
        Format("CREATE TABLE tv (k INT, v INT, PRIMARY KEY (k ASC) WITH ($0 = 1))", kParam),
        "CREATE TABLE tn (k INT, v INT, PRIMARY KEY (k ASC))",
        "CREATE TABLE tnk (a INT, b INT)",
        "CREATE INDEX tn_v ON tn (v)",
        "CREATE MATERIALIZED VIEW mv AS SELECT * FROM tn",
        "CREATE VIEW vw AS SELECT * FROM tn",
        "CREATE TABLE ptn (k INT, v INT) PARTITION BY RANGE (k)",
    }) {
      RETURN_NOT_OK(conn_->Execute(statement));
    }
    return Status::OK();
  }

  std::vector<std::string> notices_;
};

TEST_F(PgBloomFilterPrefixDdlTest, RoutesCarryKeyValue) {
  auto create = [this](const std::string& table) {
    return conn_->ExecuteFormat(
        "CREATE TABLE $0 (k1 INT, k2 INT, k3 INT, v INT, g INT GENERATED ALWAYS AS (k3 + 1) STORED,"
        " PRIMARY KEY (k1 ASC, k2 ASC) WITH ($1 = 2))", table, kParam);
  };
  // Kept by a rewrite.
  for (const auto& [table, statement] : std::vector<std::pair<std::string, std::string>>{
           {"tr", "TRUNCATE tr"},
           {"ac", "ALTER TABLE ac ADD COLUMN w FLOAT DEFAULT random()"},
           {"nt", "ALTER TABLE nt ALTER COLUMN v TYPE BIGINT"},
           {"kt", "ALTER TABLE kt ALTER COLUMN k2 TYPE BIGINT"}}) {
    ASSERT_OK(create(table));
    ASSERT_OK(conn_->Execute(statement));
    ASSERT_OK_PREPEND(CheckValue(table, 2), statement);
  }
  // None once the key is dropped, with no message about the parameter.
  for (const auto& [table, statement] : std::vector<std::pair<std::string, std::string>>{
           {"dc", "ALTER TABLE dc DROP CONSTRAINT dc_pkey"},
           {"dk", "ALTER TABLE dk DROP COLUMN k2"}}) {
    ASSERT_OK(create(table));
    ASSERT_OK(conn_->Execute(statement));
    ASSERT_OK_PREPEND(CheckValue(table, std::nullopt), statement);
  }
  ASSERT_OK(conn_->ExecuteFormat(
      "CREATE TABLE dg (k1 INT, k2 INT GENERATED ALWAYS AS (k1 * 2) STORED, v INT, "
      "PRIMARY KEY (k1 ASC, k2 ASC) WITH ($0 = 2))", kParam));
  ASSERT_OK(conn_->Execute("ALTER TABLE dg DROP COLUMN k1 CASCADE"));
  ASSERT_OK(CheckValue("dg", std::nullopt));
  // A key added without WITH to a table without one: none.
  ASSERT_OK(conn_->Execute("CREATE TABLE ak (k1 INT NOT NULL, v INT)"));
  ASSERT_OK(conn_->Execute("ALTER TABLE ak ADD PRIMARY KEY (k1 ASC)"));
  ASSERT_OK(CheckValue("ak", std::nullopt));
  ASSERT_EQ(ParamNotices(), std::vector<std::string>());

  // Partitions should keep their own values when the parent gets a primary key.
  ASSERT_OK(conn_->Execute("CREATE TABLE p (k1 INT NOT NULL, k2 INT NOT NULL, v INT) "
                           "PARTITION BY RANGE (k1)"));
  ASSERT_OK(conn_->ExecuteFormat(
      "CREATE TABLE p1 PARTITION OF p (PRIMARY KEY (k1 ASC, k2 ASC) WITH ($0 = 2)) "
      "FOR VALUES FROM (0) TO (10)", kParam));
  ASSERT_OK(conn_->ExecuteFormat(
      "CREATE TABLE p2 PARTITION OF p (PRIMARY KEY (k1 ASC, k2 ASC) WITH ($0 = 1)) "
      "FOR VALUES FROM (10) TO (20)", kParam));
  ASSERT_OK(conn_->Execute("CREATE TABLE p3 PARTITION OF p FOR VALUES FROM (20) TO (30)"));
  ASSERT_OK(CheckValue("p1", 2));
  ASSERT_OK(CheckValue("p2", 1));
  ASSERT_OK(conn_->Execute("ALTER TABLE ONLY p ADD PRIMARY KEY (k1 ASC, k2 ASC)"));
  ASSERT_OK(CheckValue("p1", 2));
  ASSERT_OK(CheckValue("p2", 1));
  auto p3_key = conn_->Execute("ALTER TABLE p3 ADD PRIMARY KEY (k1 ASC, k2 ASC)");
  LOG(INFO) << "Partition without a key after the parent's ONLY key: " << p3_key;
  ASSERT_OK(CheckValue("p3", std::nullopt));

  // The parent's key doesn't have a value, so its rebuild removes the value of the partition.
  ASSERT_OK(conn_->Execute("CREATE TABLE q (k1 INT, k2 INT, v INT, PRIMARY KEY (k1 ASC, k2 ASC)) "
                           "PARTITION BY RANGE (k1)"));
  ASSERT_OK(conn_->ExecuteFormat(
      "CREATE TABLE q1 (k1 INT, k2 INT, v INT, PRIMARY KEY (k1 ASC, k2 ASC) WITH ($0 = 2))",
      kParam));
  ASSERT_OK(conn_->Execute("ALTER TABLE q ATTACH PARTITION q1 FOR VALUES FROM (0) TO (10)"));
  ASSERT_OK(CheckValue("q1", 2));
  ASSERT_OK(conn_->Execute("ALTER TABLE q ALTER COLUMN k2 TYPE BIGINT"));
  ASSERT_OK(CheckValue("q1", std::nullopt));
}

// A type change of a key column rebuilds the key from its text. This text should not change for a
// table without the parameter.
TEST_F(PgBloomFilterPrefixDdlTest, KeyTextForRebuild) {
  ASSERT_OK(CreateTable("t", "k1 ASC, k2 ASC", std::nullopt));
  const auto text = "SELECT pg_get_constraintdef(oid) FROM pg_constraint WHERE conname = 't_pkey'";
  const auto before = ASSERT_RESULT(conn_->FetchRow<std::string>(text));
  ASSERT_STR_NOT_CONTAINS(before, "WITH");
  ASSERT_OK(conn_->Execute("ALTER TABLE t ALTER COLUMN k1 TYPE BIGINT"));
  ASSERT_OK(CheckValue("t", std::nullopt));
  ASSERT_EQ(ASSERT_RESULT(conn_->FetchRow<std::string>(text)), before);
}

// A rejected statement should not leave anything behind.
TEST_F(PgBloomFilterPrefixDdlTest, KeyValueChecked) {
  constexpr auto kInvalid = YBPgErrorCode::YB_PG_INVALID_PARAMETER_VALUE;
  constexpr auto kRangeTable =
      "CREATE TABLE t (k1 INT, k2 INT, k3 INT, v INT, "
      "PRIMARY KEY (k1 ASC, k2 ASC, k3 ASC) INCLUDE (v) WITH ($0 = $1))";
  // From the hash columns to the key columns.
  constexpr auto kHashTable =
      "CREATE TABLE t (k1 INT, k2 INT, k3 INT, v INT, PRIMARY KEY ((k1, k2) HASH, k3) "
      "WITH ($0 = $1))";
  for (const auto& [table, value, columns] : {
           std::tuple{kRangeTable, "3", 3}, {kRangeTable, "'3'", 3},
           {kHashTable, "2", 2}, {kHashTable, "3", 3}}) {
    ASSERT_OK(conn_->ExecuteFormat(table, kParam, value));
    ASSERT_OK(CheckValue("t", columns));
    ASSERT_OK(conn_->Execute(
        "INSERT INTO t SELECT i, i, i, i FROM generate_series(1, 100) i"));
    ASSERT_OK(Flush());
    for (const auto& file : ASSERT_RESULT(Files("t"))) {
      ASSERT_EQ(file, Expected(Format("DocKeyPrefixFilter.$0", columns)));
    }
    ASSERT_OK(conn_->Execute("DROP TABLE t"));
  }
  ASSERT_EQ(notices_, std::vector<std::string>()) << "A valid value gives no warning";

  for (const auto& value : {"0", "'0'", "2.6", "-1", "'abc'", "''", "2147483648", "3.0", "7e0",
                            "'00'", "'010'", "'0x3'", "'+3'", "' 3'", "4", "5"}) {
    ASSERT_OK(CheckError(conn_.get(), Format(kRangeTable, kParam, value), kInvalid, "1 to 3"));
    ASSERT_OK_PREPEND(CheckNothingLeft("t"), value);
  }
  for (const auto& value : {"0", "1", "4", "-1"}) {
    ASSERT_OK(CheckError(conn_.get(), Format(kHashTable, kParam, value), kInvalid, "2 to 3"));
    ASSERT_OK_PREPEND(CheckNothingLeft("t"), value);
  }
  for (const auto& [statement, error] : {
           // Without a value.
           std::pair{"CREATE TABLE t (k INT, PRIMARY KEY (k ASC) WITH ($0))", ""},
           {"CREATE TABLE IF NOT EXISTS t (k INT, PRIMARY KEY (k ASC) WITH ($0 = 'abc'))",
            "The only valid value is 1"},
           {"CREATE TABLE t (k1 INT, k2 INT, PRIMARY KEY ((k1, k2) HASH) WITH ($0 = 1))",
            "The only valid value is 2"}}) {
    ASSERT_OK(CheckError(conn_.get(), Format(statement, kParam), kInvalid, error));
    ASSERT_OK_PREPEND(CheckNothingLeft("t"), statement);
  }

  // The error for a temporary table should not be about colocated relations.
  const auto s = conn_->ExecuteFormat(
      "CREATE TEMP TABLE t (k INT, PRIMARY KEY (k ASC) WITH ($0 = 1))", kParam);
  ASSERT_OK(CheckOutcome(s, Outcome::kUnsupportedForm));
  ASSERT_STR_NOT_CONTAINS(ErrorText(s), "colocated");
  ASSERT_OK(CheckNothingLeft("t"));
}

// A rejected statement should not leave an implicit tablegroup.
TEST_F(PgBloomFilterPrefixDdlTest, ColocatedRejected) {
  constexpr auto kNotSupported = YBPgErrorCode::YB_PG_FEATURE_NOT_SUPPORTED;
  const auto create = Format("CREATE TABLE c (k INT, PRIMARY KEY (k ASC) WITH ($0 = 1))", kParam);
  ASSERT_OK(conn_->Execute("CREATE TABLEGROUP tg"));
  ASSERT_OK(CheckError(conn_.get(), create + " TABLEGROUP tg", kNotSupported, "colocated"));
  ASSERT_OK(CheckNothingLeft("c"));

  ASSERT_OK(conn_->Execute("CREATE DATABASE colo WITH colocation = true"));
  auto colo = ASSERT_RESULT(ConnectToDB("colo"));
  for (const auto& options : {"", " WITH (colocation = true)"}) {
    ASSERT_OK(CheckError(&colo, create + options, kNotSupported, "colocated"));
    ASSERT_EQ(ASSERT_RESULT(colo.FetchRow<PGUint64>("SELECT COUNT(*) FROM pg_yb_tablegroup")), 0);
  }
  ASSERT_OK(colo.Execute(create + " WITH (colocation = false)"));
  ASSERT_EQ(ASSERT_RESULT(KeyReloptions(&colo, "c")), Format("{$0=1}", kParam));
}

// If the new table is colocated, LIKE drops the value with a NOTICE. If it is partitioned, the
// statement fails.
TEST_F(PgBloomFilterPrefixDdlTest, LikeCopiesKeyValue) {
  ASSERT_OK(CreateTable("src", "k1 ASC, k2 ASC", 2));
  for (const auto& [clause, value] : std::vector<std::pair<std::string, std::optional<int>>>{
           {"INCLUDING ALL", 2}, {"INCLUDING INDEXES", 2}, {"", std::nullopt}}) {
    ASSERT_OK(conn_->ExecuteFormat("CREATE TABLE c (LIKE src $0)", clause));
    ASSERT_OK_PREPEND(CheckValue("c", value), clause);
    ASSERT_OK(conn_->Execute("DROP TABLE c"));
  }
  ASSERT_EQ(ParamNotices(), std::vector<std::string>());
  ASSERT_OK(CheckOutcome(
      conn_->Execute("CREATE TABLE c (LIKE src INCLUDING INDEXES) PARTITION BY RANGE (k1)"),
      Outcome::kUnsupportedForm));

  ASSERT_OK(conn_->Execute("CREATE DATABASE colo WITH colocation = true"));
  auto colo = ASSERT_RESULT(ConnectToDB("colo"));
  CollectNotices(&colo);
  ASSERT_OK(colo.ExecuteFormat(
      "CREATE TABLE src (k INT, v INT, PRIMARY KEY (k ASC) WITH ($0 = 1)) "
      "WITH (colocation = false)", kParam));
  for (bool on : {true, false}) {
    ASSERT_OK(SetSetting(on, &colo));
    notices_.clear();
    ASSERT_OK(colo.Execute("CREATE TABLE copy (LIKE src INCLUDING INDEXES)"));
    ASSERT_EQ(ASSERT_RESULT(KeyReloptions(&colo, "copy")), "none");
    ASSERT_EQ(ParamNotices().size(), 1) << AsString(notices_);
    ASSERT_STR_CONTAINS(ParamNotices().front(), "copy");
    ASSERT_OK(colo.Execute("DROP TABLE copy"));
  }
}

TEST_F(PgBloomFilterPrefixDdlTest, StatementCheck) {
  ASSERT_OK(CreateObjects());
  // Allowed only in a primary key in CREATE TABLE, also of a partition.
  ASSERT_NO_FATALS(CheckStatements(Outcome::kOk, {
      "CREATE TABLE c (k INT, PRIMARY KEY (k ASC) WITH ($0 = 1))",
      "CREATE TABLE c PARTITION OF ptn (PRIMARY KEY (k ASC) WITH ($0 = 1)) "
          "FOR VALUES FROM (0) TO (10)",
      "CREATE TABLE IF NOT EXISTS c (k INT, PRIMARY KEY (k ASC) WITH ($0 = 1))",
      "CREATE TABLE IF NOT EXISTS c (k INT PRIMARY KEY WITH ($0 = 1))",
  }));
  ASSERT_NO_FATALS(CheckStatements(Outcome::kUnsupportedForm, {
      "CREATE TABLE c (k INT, PRIMARY KEY (k ASC) WITH ($0 = 1)) PARTITION BY RANGE (k)",
      "CREATE TABLE c (k INT PRIMARY KEY) WITH ($0 = 1)",
      "CREATE TABLE c WITH ($0 = 1) AS SELECT * FROM tn",
      "CREATE MATERIALIZED VIEW c WITH ($0 = 1) AS SELECT * FROM tn",
      "CREATE TABLE c (k INT UNIQUE WITH ($0 = 1))",
      "CREATE INDEX c ON tn (v) WITH ($0 = 1)",
      "ALTER TABLE tnk ADD CONSTRAINT c PRIMARY KEY (a) WITH ($0 = 1)",
      "ALTER TABLE tv SET ($0 = 1)",
      "ALTER INDEX tv_pkey SET ($0 = 2)",
      "ALTER INDEX tv_pkey RESET ($0)",
      "ALTER MATERIALIZED VIEW mv SET ($0 = 1)",
      // A RESET on a view would otherwise succeed.
      "ALTER VIEW vw RESET ($0)",
      // The same with an IF that doesn't skip the statement.
      "CREATE TABLE IF NOT EXISTS c (k INT UNIQUE WITH ($0 = 1))",
      "CREATE TABLE IF NOT EXISTS c (k INT, PRIMARY KEY (k ASC) WITH ($0 = 1)) "
          "PARTITION BY RANGE (k)",
      "CREATE TABLE IF NOT EXISTS c WITH ($0 = 1) AS SELECT * FROM tn",
      "CREATE MATERIALIZED VIEW IF NOT EXISTS c WITH ($0 = 1) AS SELECT * FROM tn",
      "EXPLAIN CREATE TABLE IF NOT EXISTS c WITH ($0 = 1) AS SELECT * FROM tn",
      "EXPLAIN ANALYZE CREATE TABLE IF NOT EXISTS c WITH ($0 = 1) AS SELECT * FROM tn",
      "EXPLAIN CREATE MATERIALIZED VIEW IF NOT EXISTS c WITH ($0 = 1) AS SELECT * FROM tn",
      "ALTER TABLE IF EXISTS tn SET ($0 = 1)",
      "ALTER TABLE IF EXISTS tn RESET ($0)",
      "ALTER INDEX IF EXISTS tn_v SET ($0 = 1)",
      "ALTER MATERIALIZED VIEW IF EXISTS mv SET ($0 = 1)",
      "ALTER TABLE IF EXISTS tnk ADD PRIMARY KEY (a) WITH ($0 = 1)",
      "ALTER TABLE IF EXISTS tnk ADD CONSTRAINT c UNIQUE (a) WITH ($0 = 1)",
      "ALTER TABLE tn ADD COLUMN IF NOT EXISTS c INT UNIQUE WITH ($0 = 1)",
      "ALTER TABLE IF EXISTS tn ADD COLUMN c INT UNIQUE WITH ($0 = 1)",
      // PostgreSQL checks the storage parameters of an index before it looks for the index.
      "CREATE INDEX IF NOT EXISTS tn_v ON tn (v) WITH ($0 = 1)",
  }));
  ASSERT_NO_FATALS(CheckStatements(Outcome::kSkipped, {
      "CREATE TABLE IF NOT EXISTS tn (k INT, PRIMARY KEY (k ASC) WITH ($0 = 1))",
      "CREATE TABLE IF NOT EXISTS tn WITH ($0 = 1) AS SELECT 1 AS k",
      "ALTER TABLE IF EXISTS nx SET ($0 = 1)",
      "ALTER TABLE tn ADD COLUMN IF NOT EXISTS v INT UNIQUE WITH ($0 = 1)",
  }));
}

// Existing tables should not lose the value when the setting is off.
TEST_F(PgBloomFilterPrefixDdlTest, SettingOffKeepsValue) {
  ASSERT_OK(CreateTable("tv", "k1 ASC, k2 ASC", 1));
  ASSERT_OK(conn_->Execute("INSERT INTO tv VALUES (1, 1, 1, 1, 1)"));
  ASSERT_OK(SetSetting(false, conn_.get()));
  for (const auto* statement : {
      "ALTER TABLE tv ADD COLUMN w FLOAT DEFAULT random()",
      "TRUNCATE tv",
      "ALTER TABLE tv ALTER COLUMN v TYPE BIGINT",
      "ALTER TABLE tv ALTER COLUMN k2 TYPE BIGINT",
      "ALTER TABLE tv SET (yb_auto_analyze_threshold = 100)",
      "ALTER TABLE tv RESET (yb_auto_analyze_threshold)",
  }) {
    ASSERT_OK(conn_->Execute(statement));
    ASSERT_OK_PREPEND(CheckValue("tv", 1), statement);
  }
  ASSERT_OK(conn_->Execute("CREATE TABLE tl (LIKE tv INCLUDING INDEXES)"));
  ASSERT_OK(CheckValue("tl", 1));
}

} // namespace yb::pgwrapper
