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

#include <array>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <tuple>
#include <type_traits>
#include <utility>
#include <vector>

#include "libpq-fe.h" // NOLINT

#include "yb/common/transaction.pb.h"

#include "yb/util/format.h"
#include "yb/util/json_document.h"
#include "yb/util/lw_function.h"
#include "yb/util/monotime.h"
#include "yb/util/net/net_fwd.h"
#include "yb/util/result.h"
#include "yb/util/status_format.h"
#include "yb/util/subprocess.h"
#include "yb/util/type_traits.h"
#include "yb/util/uuid.h"

namespace yb::pgwrapper {

YB_DEFINE_TYPED_ENUM(PGResultFormat, int,
    ((kText, 0))
    ((kBinary, 1)));

struct PGConnClose {
  void operator()(PGconn* conn) const;
};

struct PGResultClear {
  void operator()(PGresult* result) const;
};

typedef std::unique_ptr<PGconn, PGConnClose> PGConnPtr;
typedef std::unique_ptr<PGresult, PGResultClear> PGResultPtr;

// FetchRow/GetValue<MonoDelta> return MonoDelta since POSTGRES_EPOCH_DATE
// The PGPostgresEpoch function returns this moment as MonoTime
const MonoTime& PGPostgresEpoch();

struct PGOid {};

template<class T>
inline constexpr bool IsPGFloatType =
    std::is_same_v<T, float> || std::is_same_v<T, double>;

template<class T>
inline constexpr bool IsPGIntType =
    std::is_same_v<T, int16_t> || std::is_same_v<T, int32_t> || std::is_same_v<T, int64_t>;

template<class T>
requires(IsPGIntType<T>)
struct PGNonNeg {
  using Type = T;
};

template<class T>
struct IsPGNonNegImpl : std::false_type {};

template<class T>
requires(std::is_same_v<T, PGNonNeg<typename T::Type>>)
struct IsPGNonNegImpl<T> : std::true_type {};

template<class T>
inline constexpr bool IsPGNonNeg = IsPGNonNegImpl<T>::value;

class RowAsString;

template<class T>
concept BasePGType =
    IsPGNonNeg<T> || IsPGIntType<T> || IsPGFloatType<T> ||
    std::is_same_v<T, bool> || std::is_same_v<T, std::string> || std::is_same_v<T, char> ||
    std::is_same_v<T, PGOid> || std::is_same_v<T, Uuid> || std::is_same_v<T, MonoDelta> ||
    std::is_same_v<T, JsonDocument> ||
    std::is_same_v<T, std::vector<float>> || std::is_same_v<T, RowAsString>;

template<class T>
concept OptionalPGType = StdOptionalType<T> && BasePGType<typename T::value_type>;

template<class T>
concept AllowedPGType = BasePGType<T> || OptionalPGType<T>;

template<AllowedPGType T>
struct PGTypeTraits {
  using ReturnType = T;
};

template<AllowedPGType T>
requires(IsPGNonNeg<T>)
struct PGTypeTraits<T> {
  using ReturnType = std::make_unsigned_t<typename T::Type>;
};

template<AllowedPGType T>
requires(std::is_same_v<T, PGOid>)
struct PGTypeTraits<T> {
  using ReturnType = Oid;
};

template<OptionalPGType T>
struct PGTypeTraits<T> {
  using ReturnType = std::optional<typename PGTypeTraits<typename T::value_type>::ReturnType>;
};

using PGUint16 = PGNonNeg<int16_t>;
using PGUint32 = PGNonNeg<int32_t>;
using PGUint64 = PGNonNeg<int64_t>;

template<AllowedPGType T>
using GetValueResult = Result<typename PGTypeTraits<T>::ReturnType>;

namespace libpq_utils::internal {

template<BasePGType T>
struct GetValueHelper {
  static Status CheckType(const PGresult* result, int column);
  static GetValueResult<T> Get(const PGresult* result, int row, int column);
};

} // namespace libpq_utils::internal

template<BasePGType T>
GetValueResult<T> GetValue(const PGresult* result, int row, int column) {
  using Helper = libpq_utils::internal::GetValueHelper<T>;
  RETURN_NOT_OK(Helper::CheckType(result, column));
  return Helper::Get(result, row, column);
}

template<OptionalPGType T>
GetValueResult<T> GetValue(const PGresult* result, int row, int column) {
  using Helper = libpq_utils::internal::GetValueHelper<typename T::value_type>;
  RETURN_NOT_OK(Helper::CheckType(result, column));
  if (PQgetisnull(result, row, column)) {
    return std::nullopt;
  }
  return Helper::Get(result, row, column);
}

const std::string& DefaultColumnSeparator();
const std::string& DefaultRowSeparator();

// DEPRECATED: use FetchRows instead.
Result<std::string> ToString(const PGresult* result, int row, int column);

std::string PqEscapeLiteral(const std::string& input);
std::string PqEscapeIdentifier(const std::string& input);
std::string PqEscapeStringConn(const std::string& input);
// Returns the libpq connection string `dbname='<escaped db_name>'`, which selects `db_name`
// literally whatever characters it contains.
std::string PqDbNameConnStr(const std::string& db_name);

namespace libpq_utils::internal {

template <AllowedPGType... ColumnTypes>
class RowFetcher {
 public:
  static constexpr auto kNumColumns = sizeof...(ColumnTypes);
  static_assert(kNumColumns > 1);
  using RowType = std::tuple<typename PGTypeTraits<ColumnTypes>::ReturnType...>;

  static Result<RowType> Fetch(const PGresult* res, int row) {
    RowType result;
    RETURN_NOT_OK(Update<0>(&result, res, row));
    return result;
  }

 private:
  template <size_t ColumnIdx>
  static Status Update(RowType* dest, const PGresult* res, int row) {
    using ColumnType = std::tuple_element_t<ColumnIdx, std::tuple<ColumnTypes...>>;
    std::get<ColumnIdx>(*dest) = VERIFY_RESULT(GetValue<ColumnType>(res, row, ColumnIdx));
    constexpr auto kNextColumnIdx = ColumnIdx + 1;
    if constexpr (kNextColumnIdx < kNumColumns) {
      return Update<kNextColumnIdx>(dest, res, row);
    } else {
      return Status::OK();
    }
  }
};

template <AllowedPGType ColumnType>
class RowFetcher<ColumnType> {
 public:
  static constexpr auto kNumColumns = 1;
  using RowType = typename PGTypeTraits<ColumnType>::ReturnType;

  static Result<RowType> Fetch(const PGresult* res, int row) {
    return GetValue<ColumnType>(res, row, 0);
  }
};

template <AllowedPGType... Args>
class FetchHelper {
  using Fetcher = RowFetcher<Args...>;
  using RowType = typename Fetcher::RowType;
  using RowsType = std::vector<RowType>;
  using RowResult = Result<RowType>;
  using RowsResult = Result<RowsType>;

 public:
  static RowResult FetchRow(Result<PGResultPtr>&& source) {
    return FetchRow(VERIFY_RESULT(CheckSource(std::move(source))).get());
  }

  static RowsResult FetchRows(Result<PGResultPtr>&& source) {
    return FetchRows(VERIFY_RESULT(CheckSource(std::move(source))).get());
  }

 private:
  static RowResult FetchRow(const PGresult* source) {
    SCHECK_EQ(PQntuples(source), 1, RuntimeError, "Unexpected number of rows");
    return Fetcher::Fetch(source, 0);
  }

  static RowsResult FetchRows(const PGresult* source) {
    RowsType result;
    auto num_rows = PQntuples(source);
    result.reserve(num_rows);
    for (int row = 0; row < num_rows; ++row) {
      result.push_back(VERIFY_RESULT(Fetcher::Fetch(source, row)));
    }
    return result;
  }

  static Result<PGResultPtr> CheckSource(Result<PGResultPtr>&& source) {
    if (source.ok()) {
      SCHECK_EQ(
          PQnfields(source->get()), Fetcher::kNumColumns,
          RuntimeError, "Unexpected number of columns");
    }
    return source;
  }
};

template <>
class FetchHelper<RowAsString> {
  using RowsType = std::vector<std::string>;
  using RowsResult = Result<RowsType>;

 public:
  static RowsResult FetchRows(Result<PGResultPtr>&& source);
};

struct CopyOptions {
  std::optional<size_t> rows_per_txn{};
};

class CopyController;

class RowMakerImpl {
 public:
  explicit RowMakerImpl(CopyController& impl) : impl_(impl) {}

  template<class... Args>
  void operator()(const Args&... args) {
    StartRow(sizeof...(Args));
    DoPut(args...);
  }

 private:
  template<class T, class... Tail>
  void DoPut(const T& v, const Tail&... tail) {
    Put(v);
    if constexpr (sizeof...(Tail) > 0) {
      DoPut(tail...);
    }
  }

  void Put(int32_t value);
  void Put(int64_t value);
  void Put(std::string_view value);
  void StartRow(uint16_t columns);

  CopyController& impl_;
};

template<class... Args>
class RowMaker {
 public:
  explicit RowMaker(CopyController& controller) : impl_(controller) {}

  void operator()(const Args&... args) { impl_(args...); }

 private:
  RowMakerImpl impl_;
};

template<class T, class... Args>
auto MakeRowMaker(CopyController& controller, void (T::*)(RowMaker<Args...>&) const) {
  return RowMaker<Args...>{controller};
}

} // namespace libpq_utils::internal

class PGConn {
 public:
  ~PGConn();

  PGConn(PGConn&& rhs);
  PGConn& operator=(PGConn&& rhs);

  // Pass in an optional conn_str_for_log for logging purposes. This is used in case
  // conn_str contains sensitive information (e.g. password).
  static Result<PGConn> Connect(
      const std::string& conn_str,
      bool simple_query_protocol,
      const std::string& conn_str_for_log,
      const std::function<bool()>& should_stop = {}) {
    return Connect(conn_str,
                   CoarseMonoClock::Now() + MonoDelta::FromSeconds(60) /* deadline */,
                   simple_query_protocol,
                   conn_str_for_log,
                   should_stop);
  }
  // If should_stop is provided, the retry loop gives up as soon as it returns true (e.g. the caller
  // is shutting down). This is checked between connection attempts, not during one.
  static Result<PGConn> Connect(
      const std::string& conn_str,
      CoarseTimePoint deadline,
      bool simple_query_protocol,
      const std::string& conn_str_for_log,
      const std::function<bool()>& should_stop = {});

  // Reconnect.
  void Reset();

  // Execute a query that does not return any results.
  // If show_query_in_error is set, the query will be included in the error message.
  // If ignore_empty_query is set, an empty query or a query containing only comments will not
  // result in an error.
  Status Execute(
      const std::string& command, bool show_query_in_error = true, bool ignore_empty_query = false);

  template <class... Args>
  Status ExecuteFormat(const std::string& format, Args&&... args) {
    return Execute(Format(format, std::forward<Args>(args)...));
  }

  bool IsBusy();

  ConnStatusType ConnStatus();

  Result<PGResultPtr> Fetch(
      const std::string& command,
      std::optional<PGResultFormat> data_format = std::nullopt,
      const std::vector<const char*>& params = {});

  template <class... Args>
  requires(sizeof...(Args) > 0)
  Result<PGResultPtr> FetchFormat(const std::string& format, Args&&... args) {
    return Fetch(Format(format, std::forward<Args>(args)...));
  }

  // Fetches data matrix of specified size. I.e. exact number of rows and columns are expected.
  Result<PGResultPtr> FetchMatrix(const std::string& command, int rows, int columns);

  // Named prepared statement over the extended protocol: Prepare sends Parse+Sync, FetchPrepared
  // sends Bind+Describe+Execute+Sync, i.e. a protocol cycle without a Parse.
  Status Prepare(const std::string& stmt_name, const std::string& query);
  Result<PGResultPtr> FetchPrepared(
      const std::string& stmt_name, const std::vector<const char*>& params = {});

  // TODO (#30816): FetchRow<T> for non-string types fails on simple query protocol connections
  template <class... Args>
  auto FetchRow(const std::string& query) {
    return libpq_utils::internal::FetchHelper<Args...>::FetchRow(Fetch(query));
  }

  template <class... Args>
  auto FetchRows(const std::string& query) {
    return libpq_utils::internal::FetchHelper<Args...>::FetchRows(Fetch(query));
  }

  // The following two methods are really important because they convenient way for checking table
  // content and debugging tests.
  // Please do not remove them. Consult @sergei if you have any questions.
  Result<std::string> FetchRowAsString(
      const std::string& command, const std::string& sep = DefaultColumnSeparator());
  Result<std::string> FetchAllAsString(const std::string& command,
      const std::string& column_sep = DefaultColumnSeparator(),
      const std::string& row_sep = DefaultRowSeparator());

  Status StartTransaction(IsolationLevel isolation_level);
  Status CommitTransaction();
  Status RollbackTransaction();

  Status TestFailDdl(const std::string& ddl_to_fail);

  void SetNoticeProcessor(PQnoticeProcessor proc, void* arg) {
    PQsetNoticeProcessor(impl_.get(), proc, arg);
  }

  // Would this query use an index [only] scan?
  Result<bool> HasIndexScan(const std::string& query);
  Result<bool> HasScanType(const std::string& query, const std::string expected_scan_type);

  template<class... Args>
  using RowMaker = libpq_utils::internal::RowMaker<Args...>;
  using CopyOptions = libpq_utils::internal::CopyOptions;
  using CopyController = libpq_utils::internal::CopyController;

  template<class RowProvider, class... Args>
  Status CopyFromStdin(
      std::string_view table, const RowProvider& row_provider, const CopyOptions& options = {}) {
    return DoCopyFromStdin(
        table, options,
        make_lw_function([&row_provider](CopyController& controller) {
          auto maker = MakeRowMaker(controller, &RowProvider::operator());
          row_provider(maker);
        }));
  }

  [[nodiscard]] int BackendPID() const;

 private:
  using ControllerReceiver = LWFunction<void(CopyController&)>;

  Status DoCopyFromStdin(
      std::string_view table, const CopyOptions& options, const ControllerReceiver& receiver);

  PGConn(PGConnPtr ptr, bool simple_query_protocol);

  using CopyBuffer = std::array<char, 2048>;

  PGConnPtr impl_;
  bool simple_query_protocol_;
  std::unique_ptr<CopyBuffer> copy_buffer_;
};

// Settings to pass to PGConnBuilder.
// Wire names for the YbInternalConnKind values from
// src/postgres/src/include/yb_internal_conn.h. Keep this header free of any
// postgres include just so libpq_utils stays usable from build targets that
// don't link the postgres backend.
//
// To add a new kind: append the constant here AND add a descriptor row in
// yb_internal_conn.c with the same wire name.
namespace YbInternalConnKindWireName {
inline constexpr std::string_view kRelcacheInit = "relcache_init";
inline constexpr std::string_view kGlobalView = "global_view";
inline constexpr std::string_view kAutoAnalyze = "auto_analyze";
inline constexpr std::string_view kXClusterDdlQueue = "xcluster_ddl_queue";
inline constexpr std::string_view kXClusterSetup = "xcluster_setup";
inline constexpr std::string_view kOnlineSchemaChangeBackfill = "online_schema_change_backfill";
}  // namespace YbInternalConnKindWireName

struct PGConnSettings {
  constexpr static const char* kDefaultUser = "postgres";

  std::string host = {};
  uint16_t port;
  std::string dbname = {};
  std::string user = kDefaultUser;
  std::string password = {};
  std::string replication = {};
  // Command-line options sent to the backend at connection start, e.g. "-c name=value".
  std::string options = {};
  size_t connect_timeout = 0;
  // Wire name of the YbInternalConnKind this connection should be assigned.
  // Empty for a regular client connection.
  std::string yb_internal_conn_kind = {};
  // If set, the connect retry loop gives up as soon as this returns true (e.g. the owning server is
  // shutting down). Checked between connection attempts, not during one. Carried by the builder, so
  // it also applies to any later reconnect made from a stored builder.
  std::function<bool()> should_stop = {};
};

class PGConnBuilder {
 public:
  explicit PGConnBuilder(const PGConnSettings& settings);
  Result<PGConn> Connect(bool simple_query_protocol = false) const;

 private:
  const std::string conn_str_;
  const std::string conn_str_for_log_;
  const size_t connect_timeout_;
  const std::function<bool()> should_stop_;
};

Result<PGConn> Execute(Result<PGConn> connection, const std::string& query);
Result<PGConn> SetHighPriTxn(Result<PGConn> connection);
Result<PGConn> SetLowPriTxn(Result<PGConn> connection);
Result<PGConn> SetDefaultTransactionIsolation(
    Result<PGConn> connection, IsolationLevel isolation_level);
Result<IsolationLevel> EffectiveIsolationLevel(PGConn* conn);
Status SetMaxBatchSize(PGConn* conn, size_t max_batch_size);
Status SetDefaultTransactionIsolation(PGConn& conn, IsolationLevel isolation_level);

class PGConnPerf {
 public:
  explicit PGConnPerf(PGConn* conn);
  ~PGConnPerf();
 private:
  Subprocess process_;
};

// Utility function for creating internal pg connections (ie local connection using yb-tserver-key
// authentication).
PGConnBuilder CreateInternalPGConnBuilder(
    const HostPort& pgsql_proxy_bind_address, const std::string& database_name,
    std::string_view user, uint64_t postgres_auth_key,
    const std::optional<CoarseTimePoint>& deadline,
    std::string_view yb_internal_conn_kind = {},
    std::function<bool()> should_stop = {});

Result<std::string> ResultAsString(
    PGresult* res, const std::string& column_sep = DefaultColumnSeparator(),
    const std::string& row_sep = DefaultRowSeparator());

Result<bool> TryTerminateBackendWithRunningQuery(
    PGConn& conn, int backend_pid, uint32_t min_query_running_time_msecs);

// Waits until the master's LISTEN/NOTIFY bootstrap (a PG backend on yb_system running CREATE TABLE
// pg_yb_notifications, then CREATE PUBLICATION) has finished, so its RPCs, locks, sessions and
// catalog writes no longer overlap the test. NOTE: this covers only the first run. A restarted
// master re-runs the bootstrap as a no-op, and this returns at once because the publication exists.
// LibPqTestBase and PgMiniTestBase wrap this as a no-arg member; other fixtures pass a lambda that
// connects to yb_system.
Status WaitForListenNotifyBootstrap(
    const std::function<Result<PGConn>()>& connect_to_yb_system,
    MonoDelta timeout = MonoDelta::FromSeconds(60));

} // namespace yb::pgwrapper
