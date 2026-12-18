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

#include "yb/yql/pgwrapper/libpq_utils.h"

#include <chrono>
#include <concepts>
#include <span>

#include <boost/algorithm/string/predicate.hpp>
#include <boost/algorithm/string/replace.hpp>
#include <boost/preprocessor/seq/for_each.hpp>

#include "yb/ash/wait_state.h"

#include "yb/common/pgsql_error.h"

#include "yb/gutil/casts.h"
#include "yb/gutil/endian.h"

#include "yb/master/master_defaults.h"

#include "yb/util/backoff_waiter.h"
#include "yb/util/dist_trace.h"
#include "yb/util/endian_util.h"
#include "yb/util/enums.h"
#include "yb/util/format.h"
#include "yb/util/json_document.h"
#include "yb/util/logging.h"
#include "yb/util/monotime.h"
#include "yb/util/net/net_util.h"
#include "yb/util/pg_util.h"
#include "yb/util/status_format.h"
#include "yb/util/status_log.h"
#include "yb/util/string_util.h"

using namespace std::literals;

namespace yb::pgwrapper {

const std::string& DefaultColumnSeparator() {
  static const std::string result = ", ";
  return result;
}

const std::string& DefaultRowSeparator() {
  static const std::string result = "; ";
  return result;
}

const MonoTime& PGPostgresEpoch() {
  // Jan 01 2000 00:00:00 GMT+0000
  static const auto result = MonoTime::FromDuration(946684800s);
  return result;
}

std::string PqEscapeStringConn(const std::string& input);

namespace {

// Converts the given element of the ExecStatusType enum to a string.
std::string ExecStatusTypeToStr(ExecStatusType exec_status_type) {
#define EXEC_STATUS_SWITCH_CASE(r, data, item) case item: return BOOST_PP_STRINGIZE(item);
#define EXEC_STATUS_TYPE_ENUM_ELEMENTS \
    (PGRES_EMPTY_QUERY) \
    (PGRES_COMMAND_OK) \
    (PGRES_TUPLES_OK) \
    (PGRES_COPY_OUT) \
    (PGRES_COPY_IN) \
    (PGRES_BAD_RESPONSE) \
    (PGRES_NONFATAL_ERROR) \
    (PGRES_FATAL_ERROR) \
    (PGRES_COPY_BOTH) \
    (PGRES_SINGLE_TUPLE) \
    (PGRES_PIPELINE_SYNC) \
    (PGRES_PIPELINE_ABORTED) \
    (PGRES_TUPLES_CHUNK)
  switch (exec_status_type) {
    BOOST_PP_SEQ_FOR_EACH(EXEC_STATUS_SWITCH_CASE, ~, EXEC_STATUS_TYPE_ENUM_ELEMENTS)
  }
#undef EXEC_STATUS_SWITCH_CASE
#undef EXEC_STATUS_TYPE_ENUM_ELEMENTS
  return Format("Unknown ExecStatusType ($0)", exec_status_type);
}

YBPgErrorCode GetSqlState(PGresult* result) {
  auto exec_status_type = PQresultStatus(result);
  if (exec_status_type == ExecStatusType::PGRES_COMMAND_OK ||
      exec_status_type == ExecStatusType::PGRES_TUPLES_OK) {
    return YBPgErrorCode::YB_PG_SUCCESSFUL_COMPLETION;
  }

  const char* sqlstate_str = PQresultErrorField(result, PG_DIAG_SQLSTATE);
  if (sqlstate_str == nullptr) {
    auto err_msg = PQresultErrorMessage(result);
    YB_LOG_EVERY_N_SECS(WARNING, 5)
        << "SQLSTATE is not defined for result with "
        << "error message: " << (err_msg ? err_msg : "N/A") << ", "
        << "PQresultStatus: " << ExecStatusTypeToStr(exec_status_type);
    return YBPgErrorCode::YB_PG_INTERNAL_ERROR;
  }

  CHECK_EQ(5, strlen(sqlstate_str))
      << "sqlstate_str: " << sqlstate_str
      << ", PQresultStatus: " << ExecStatusTypeToStr(exec_status_type);

  uint32_t sqlstate = 0;

  for (int i = 0; i < 5; ++i) {
    sqlstate |= (sqlstate_str[i] - '0') << (6 * i);
  }
  return static_cast<YBPgErrorCode>(sqlstate);
}

std::string BuildConnectionString(const PGConnSettings& settings, bool mask_password = false) {
  std::string result;
  result.reserve(512);
  result += Format("host=$0 port=$1", settings.host, settings.port);
  if (!settings.dbname.empty()) {
    result += " " + PqDbNameConnStr(settings.dbname);
  }
  if (settings.connect_timeout) {
    result += Format(" connect_timeout=$0", settings.connect_timeout);
  }
  if (!settings.user.empty()) {
    result += Format(" user=$0", PqEscapeStringConn(settings.user));
  }
  if (!settings.password.empty()) {
    result += Format(" password=$0", mask_password ? "<REDACTED>" : settings.password);
  }
  if (!settings.replication.empty()) {
    result += Format(" replication=$0", PqEscapeStringConn(settings.replication));
  }
  if (!settings.yb_internal_conn_kind.empty()) {
    result += Format(
        " yb_internal_conn_kind=$0", PqEscapeStringConn(settings.yb_internal_conn_kind));
  }
  return result;
}

std::string FormPQErrorMessage(const char* msg) {
  std::string result(msg);
  // Avoid double newline (postgres adds a newline after the error message).
  if (!result.empty() && result.back() == '\n') {
    result.pop_back();
  }
  return result;
}

std::string GetPQErrorMessage(const PGresult* res) {
  return FormPQErrorMessage(PQresultErrorMessage(res));
}

std::string GetPQErrorMessage(const PGconn* conn) {
  return FormPQErrorMessage(PQerrorMessage(conn));
}

Result<char*> GetValueWithLength(const PGresult* result, int row, int column, size_t size) {
  size_t len = PQgetlength(result, row, column);
  if (len != size) {
    return STATUS_FORMAT(Corruption, "Bad column length: $0, expected: $1, row: $2, column: $3",
                         len, size, row, column);
  }
  return PQgetvalue(result, row, column);
}

Slice CellSlice(const PGresult* result, int row, int column) {
  return Slice(PQgetvalue(result, row, column), PQgetlength(result, row, column));
}

template<class T>
Result<T> GetValueImpl(const PGresult* result, int row, int column) {
  if constexpr (std::is_same_v<T, bool> || std::is_same_v<T, char>) {
    static_assert(sizeof(bool) == sizeof(char));
    return *VERIFY_RESULT(GetValueWithLength(result, row, column, 1));
  } else if constexpr (std::is_same_v<T, std::uint16_t>) {
    return BigEndian::Load16(
        VERIFY_RESULT(GetValueWithLength(result, row, column, sizeof(uint16_t))));
  } else if constexpr (std::is_same_v<T, std::uint32_t>) {
    return BigEndian::Load32(
        VERIFY_RESULT(GetValueWithLength(result, row, column, sizeof(uint32_t))));
  } else if constexpr (std::is_same_v<T, std::uint64_t>) {
    return BigEndian::Load64(
        VERIFY_RESULT(GetValueWithLength(result, row, column, sizeof(uint64_t))));
  } else if constexpr (std::is_same_v<T, std::string>) {
    return CellSlice(result, row, column).ToBuffer();
  } else if constexpr (std::is_same_v<T, Uuid>) {
    return Uuid::FromSlice(CellSlice(result, row, column));
  }
  if constexpr (std::is_same_v<T, std::vector<float>>) {
    auto slice = CellSlice(result, row, column);
    if (slice.size() < 4) {
      return STATUS_FORMAT(Corruption, "Too small data for float vector: $0", slice.size());
    }
    auto input = slice.data();
    auto size = Read<uint16_t, BigEndian>(input);
    size_t expected_size = 4 + size * sizeof(float);
    if (slice.size() != expected_size) {
      return STATUS_FORMAT(
          Corruption, "Wrong data size for float vector: $0, expected: $1",
          slice.size(), expected_size);
    }
    input += 2;
    std::vector<float> vec;
    vec.reserve(size);
    while (input != slice.end()) {
      vec.push_back(bit_cast<float>(Read<uint32_t, BigEndian>(input)));
    }
    return vec;
  }
}

template<class F>
struct FloatTraits {
  using FloatType = F;
  using IntType = uint32_t;
};

template<class F>
requires(std::is_same_v<F, double>)
struct FloatTraits<F> {
  using FloatType = F;
  using IntType = uint64_t;
};

std::vector<std::string> PerfArguments(int pid) {
  return {"perf", "record", "-g", Format("-p$0", pid), Format("-o/tmp/perf.$0.data", pid)};
}

Result<std::string> RowToString(PGresult* result, int row, const std::string& sep) {
  int cols = PQnfields(result);
  std::string line;
  for (int col = 0; col != cols; ++col) {
    if (col) {
      line += sep;
    }
    line += VERIFY_RESULT(ToString(result, row, col));
  }
  return line;
}

constexpr Oid BOOLOID = 16;
constexpr Oid CHAROID = 18;
constexpr Oid NAMEOID = 19;
constexpr Oid INT8OID = 20;
constexpr Oid INT2OID = 21;
constexpr Oid INT4OID = 23;
constexpr Oid TEXTOID = 25;
constexpr Oid OIDOID = 26;
constexpr Oid JSONOID = 114;
constexpr Oid FLOAT4OID = 700;
constexpr Oid FLOAT8OID = 701;
constexpr Oid BPCHAROID = 1042;
constexpr Oid VARCHAROID = 1043;
constexpr Oid TIMESTAMPOID = 1114;
constexpr Oid TIMESTAMPTZOID = 1184;
constexpr Oid CSTRINGOID = 2275;
constexpr Oid UUIDOID = 2950;
constexpr Oid JSONBOID = 3802;
constexpr Oid VECTOROID = 8078;
constexpr Oid BSONOID = 8095;
constexpr Oid GRAPHIDOID = 8116;

template<BasePGType T>
bool IsValidType(Oid pg_type) {
  if constexpr (std::is_same_v<T, std::string>) {
    switch(pg_type) {
      case NAMEOID: [[fallthrough]];
      case TEXTOID: [[fallthrough]];
      case JSONOID: [[fallthrough]];
      case BPCHAROID: [[fallthrough]];
      case VARCHAROID: [[fallthrough]];
      case JSONBOID: [[fallthrough]];
      case BSONOID: [[fallthrough]];
      case CSTRINGOID: return true;
    }
    return false;
  } else if constexpr (std::is_same_v<T, char>) { // NOLINT
    switch(pg_type) {
      case CHAROID:  [[fallthrough]];
      case BPCHAROID: return true;
    }
    return false;
  } else if constexpr (std::is_same_v<T, MonoDelta>) { // NOLINT
    switch(pg_type) {
      case TIMESTAMPOID:  [[fallthrough]];
      case TIMESTAMPTZOID: return true;
    }
    return false;
  } else if constexpr (std::is_same_v<T, bool>) {
    return pg_type == BOOLOID;
  } else if constexpr (std::is_same_v<T, int16_t>) {
    return pg_type == INT2OID;
  } else if constexpr (std::is_same_v<T, int32_t>) {
    return pg_type == INT4OID;
  } else if constexpr (std::is_same_v<T, int64_t>) {
    return pg_type == INT8OID || pg_type == GRAPHIDOID;
  } else if constexpr (std::is_same_v<T, float>) {
    return pg_type == FLOAT4OID;
  } else if constexpr (std::is_same_v<T, double>) {
    return pg_type == FLOAT8OID;
  } else if constexpr (std::is_same_v<T, PGOid>) {
    return pg_type == OIDOID;
  } else if constexpr (std::is_same_v<T, Uuid>) {
    return pg_type == UUIDOID;
  } else if constexpr (std::is_same_v<T, std::vector<float>>) {
    return pg_type == VECTOROID;
  } else if constexpr (std::is_same_v<T, JsonDocument>) { // NOLINT
    switch (pg_type) {
      case JSONOID: [[fallthrough]];
      case JSONBOID: return true;
    }
    return false;
  }
}

template<BasePGType T>
requires(IsPGNonNeg<T>)
bool IsValidType(Oid pg_type) {
  return IsValidType<typename T::Type>(pg_type);
}

// Error status of a failed result, carrying its SQLSTATE and error message.
Status PGResultErrorStatus(PGresult* result, std::string_view prefix) {
  const auto msg = GetPQErrorMessage(result);
  return STATUS(
      NetworkError, Format("$0: $1, message: $2", prefix, PQresultStatus(result), msg),
      Slice() /* msg2 */,
      PgsqlError(GetSqlState(result))).CloneAndAddErrorCode(AuxilaryMessage(msg));
}

Result<PGResultPtr> CheckResult(PGResultPtr src, const std::string& command) {
  auto* result = src.get();
  const auto status = PQresultStatus(result);
  switch(status) {
    case ExecStatusType::PGRES_TUPLES_OK: [[fallthrough]];
    case ExecStatusType::PGRES_COPY_IN:
      return src;

    case ExecStatusType::PGRES_COPY_BOTH:        [[fallthrough]];
    case ExecStatusType::PGRES_COPY_OUT:         [[fallthrough]];
    case ExecStatusType::PGRES_COMMAND_OK:       [[fallthrough]];
    case ExecStatusType::PGRES_EMPTY_QUERY:      [[fallthrough]];
    case ExecStatusType::PGRES_BAD_RESPONSE:     [[fallthrough]];
    case ExecStatusType::PGRES_NONFATAL_ERROR:   [[fallthrough]];
    case ExecStatusType::PGRES_FATAL_ERROR:      [[fallthrough]];
    case ExecStatusType::PGRES_SINGLE_TUPLE:     [[fallthrough]];
    case ExecStatusType::PGRES_PIPELINE_SYNC:    [[fallthrough]];
    case ExecStatusType::PGRES_PIPELINE_ABORTED: [[fallthrough]];
    case ExecStatusType::PGRES_TUPLES_CHUNK:
      break;
  }

  return PGResultErrorStatus(result, Format("Fetch '$0' failed", command));
}

constexpr std::initializer_list<std::pair<IsolationLevel, std::string_view>> kTxnIsoLevelMapping =
    {{IsolationLevel::READ_COMMITTED, "READ COMMITTED"},
     {IsolationLevel::SNAPSHOT_ISOLATION, "REPEATABLE READ"},
     {IsolationLevel::SERIALIZABLE_ISOLATION, "SERIALIZABLE"}};

Result<std::string_view> ToPgTxnIsolationLevel(IsolationLevel isolation_level) {
  auto it = std::ranges::find_if(
      kTxnIsoLevelMapping,
      [isolation_level](const auto& item) { return item.first == isolation_level; });
  RSTATUS_DCHECK(
      it != kTxnIsoLevelMapping.end(), NotFound, "Unknown isolation level $0", isolation_level);
  return it->second;
}

Result<IsolationLevel> FromPgTxnIsolationLevel(std::string_view pg_isolation_level) {
  auto it = std::ranges::find_if(
      kTxnIsoLevelMapping,
      [pg_isolation_level](const auto& item) {
        return boost::iequals(pg_isolation_level, item.second);
      });
  RSTATUS_DCHECK(
      it != kTxnIsoLevelMapping.end(),
      NotFound, "Unknown pg isolation level $0", pg_isolation_level);
  return it->first;
}

Result<std::string> SetDefaultTransactionIsolationQuery(IsolationLevel isolation_level) {
  RSTATUS_DCHECK(
      isolation_level != NON_TRANSACTIONAL,
      InvalidArgument, "default transaction_isolation non-transactional is invalid");
  return Format(
      "SET default_transaction_isolation = '$0'",
      VERIFY_RESULT(ToPgTxnIsolationLevel(isolation_level)));
}

}  // namespace

namespace libpq_utils::internal {

template<BasePGType T>
Status GetValueHelper<T>::CheckType(const PGresult* result, int column) {
  const auto pg_type = PQftype(result, column);
  SCHECK(
      IsValidType<T>(pg_type), Corruption,
      "Unexpected type $0 of column #$1 ('$2')", pg_type, column, PQfname(result, column));
  return Status::OK();
}

template<BasePGType T>
GetValueResult<T> GetValueHelper<T>::Get(const PGresult* result, int row, int column) {
  SCHECK(
      (!PQgetisnull(result, row, column)),
      Corruption, "Unexpected NULL value at row: $0, column: $1", row, column);

  if constexpr (IsPGNonNeg<T>) {
    const auto value = VERIFY_RESULT(GetValueHelper<typename T::Type>::Get(result, row, column));
    SCHECK_GE(value, 0, Corruption, "Bad narrow cast");
    return value;
  } else if constexpr (IsPGFloatType<T>) { // NOLINT
    using FloatType = typename FloatTraits<T>::FloatType;
    using IntType = typename FloatTraits<T>::IntType;
    static_assert(sizeof(FloatType) == sizeof(IntType), "Wrong sizes");
    const auto value = VERIFY_RESULT(GetValueImpl<IntType>(result, row, column));
    return *pointer_cast<const FloatType*>(&value);
  } else if constexpr (IsPGIntType<T>) {
    return GetValueImpl<std::make_unsigned_t<T>>(result, row, column);
  } else if constexpr (std::is_same_v<T, MonoDelta>) { // NOLINT
    return MonoDelta::FromMicroseconds(
        VERIFY_RESULT(GetValueHelper<int64_t>::Get(result, row, column)));
  } else if constexpr (std::is_same_v<T, JsonDocument>) { // NOLINT
    JsonDocument doc;
    RETURN_NOT_OK(doc.Parse(VERIFY_RESULT(GetValueHelper<std::string>::Get(result, row, column))));
    return doc;
  } else {
    return GetValueImpl<typename PGTypeTraits<T>::ReturnType>(result, row, column);
  }
}

template struct GetValueHelper<int16_t>;
template struct GetValueHelper<int32_t>;
template struct GetValueHelper<int64_t>;
template struct GetValueHelper<PGUint16>;
template struct GetValueHelper<PGUint32>;
template struct GetValueHelper<PGUint64>;
template struct GetValueHelper<float>;
template struct GetValueHelper<double>;
template struct GetValueHelper<bool>;
template struct GetValueHelper<std::string>;
template struct GetValueHelper<char>;
template struct GetValueHelper<PGOid>;
template struct GetValueHelper<Uuid>;
template struct GetValueHelper<MonoDelta>;
template struct GetValueHelper<JsonDocument>;

FetchHelper<RowAsString>::RowsResult FetchHelper<RowAsString>::FetchRows(
    Result<PGResultPtr>&& source) {
  auto result = VERIFY_RESULT(std::move(source));
  RowsType rows;
  auto num_rows = PQntuples(result.get());
  rows.reserve(num_rows);
  for (decltype(num_rows) row = 0; row < num_rows; ++row) {
    rows.push_back(VERIFY_RESULT(RowToString(result.get(), row, DefaultColumnSeparator())));
  }
  return rows;
}

class CopyStoreInt {
  static void DoStore(uint16_t value, char* buf) { BigEndian::Store16(buf, value); }
  static void DoStore(uint32_t value, char* buf) { BigEndian::Store32(buf, value); }
  static void DoStore(uint64_t value, char* buf) { BigEndian::Store64(buf, value); }

 public:
  static constexpr size_t kMaxSize = sizeof(uint64_t);

  template<class T>
  requires(std::integral<T> && requires (T t) { DoStore(std::make_unsigned_t<T>{}, nullptr); })
  static char* Store(T value, char* buf) {
    using UT = std::make_unsigned_t<T>;
    static_assert(sizeof(UT) <= kMaxSize);
    DoStore(static_cast<UT>(value), buf);
    return buf + sizeof(UT);
  }
};

template<class T>
concept CopyProtocolInt = requires (const T& t) { CopyStoreInt::Store(t, nullptr); };

class CopyController {
  static constexpr size_t kNumOfAlwaysAvailableBytes = CopyStoreInt::kMaxSize * 2;

 public:
  template<size_t N>
  requires(N > kNumOfAlwaysAvailableBytes)
  CopyController(
      PGconn* conn, std::span<char, N> buffer, std::string_view table, CopyOptions options)
      : conn_(conn), buffer_(buffer), pos_(&buffer_.front()) {
    const auto command = Format(
        "COPY $0 FROM STDIN WITH (FORMAT BINARY$1)",
        table,
        options.rows_per_txn
            ? Format(", ROWS_PER_TRANSACTION $0", options.rows_per_txn)
            : std::string());
    status_ = ResultToStatus(CheckResult(
        PGResultPtr(PQexecParams(conn_, command.c_str(), 0, nullptr, nullptr, nullptr, nullptr, 0)),
        command));
    Write("PGCOPY\n\xff\r\n\0\0\0\0\0\0\0\0\0"sv);
  }

  Status Finalize() {
    Write(static_cast<uint16_t>(0xFFFF));
    RETURN_NOT_OK(DoFlush());
    const auto res = PQputCopyEnd(conn_, nullptr);
    SCHECK(res > 0, NetworkError, "Put copy end failed: $0", res);

    PGResultPtr result(PQgetResult(conn_));
    const auto status = PQresultStatus(result.get());
    switch(status) {
      case ExecStatusType::PGRES_COPY_BOTH:  [[fallthrough]];
      case ExecStatusType::PGRES_COPY_IN:    [[fallthrough]];
      case ExecStatusType::PGRES_COPY_OUT:   [[fallthrough]];
      case ExecStatusType::PGRES_COMMAND_OK:
        return Status::OK();

      case ExecStatusType::PGRES_EMPTY_QUERY:      [[fallthrough]];
      case ExecStatusType::PGRES_TUPLES_OK:        [[fallthrough]];
      case ExecStatusType::PGRES_BAD_RESPONSE:     [[fallthrough]];
      case ExecStatusType::PGRES_NONFATAL_ERROR:   [[fallthrough]];
      case ExecStatusType::PGRES_FATAL_ERROR:      [[fallthrough]];
      case ExecStatusType::PGRES_SINGLE_TUPLE:     [[fallthrough]];
      case ExecStatusType::PGRES_PIPELINE_SYNC:    [[fallthrough]];
      case ExecStatusType::PGRES_PIPELINE_ABORTED: [[fallthrough]];
      case ExecStatusType::PGRES_TUPLES_CHUNK:
        break;
    }
    return PGResultErrorStatus(result.get(), "Copy end failed, status");
  }

 private:
  friend class RowMakerImpl;

  template<CopyProtocolInt T, CopyProtocolInt... Args>
  void Write(T v1, Args... v2) {
    static_assert(sizeof...(v2) < 2);
    if (!status_.ok()) {
      return;
    }
    DCHECK_GE(BytesLeft(), kNumOfAlwaysAvailableBytes);
    pos_ = CopyStoreInt::Store(v1, pos_);
    if constexpr (sizeof...(v2) == 1) {
      pos_ = CopyStoreInt::Store(v2..., pos_);
    }
    Flush();
  }

  void Write(std::span<const char> buf) {
    for (const auto* p = buf.data(), *end = buf.data() + buf.size(); status_.ok();) {
      const auto count = std::min(BytesLeft(), static_cast<size_t>(end - p));
      memcpy(pos_, p, count);
      p += count;
      pos_ += count;
      if (p == end) {
        break;
      }
      Flush();
    }
    Flush();
  }

  size_t BytesLeft() const {
    return &buffer_.back() - pos_ + 1;
  }

  void Flush() {
    if (status_.ok()) {
      status_ = DoFlush(/* force_flush = */ false);
    }
  }

  Status DoFlush(bool force_flush = true) {
    const auto* begin = buffer_.data();
    const auto len = pos_ - begin;
    if ((len > 0 && force_flush) || len + kNumOfAlwaysAvailableBytes > buffer_.size()) {
      pos_ = &buffer_.front();
      const auto res = PQputCopyData(conn_, begin, narrow_cast<int>(len));
      SCHECK(res >= 0, NetworkError, "Put copy data failed: $0", res);
    }
    return Status::OK();
  }

  PGconn* conn_;
  std::span<char> buffer_;
  char* pos_;
  Status status_{Status::OK()};
};

template<class T>
auto FieldSize(T value) {
  return static_cast<uint32_t>(value);
}

void RowMakerImpl::Put(int32_t value) {
  impl_.Write(FieldSize(4), value);
}

void RowMakerImpl::Put(int64_t value) {
  impl_.Write(FieldSize(8), value);
}

void RowMakerImpl::Put(std::string_view value) {
  impl_.Write(FieldSize(value.size()));
  impl_.Write(value);
}

void RowMakerImpl::StartRow(uint16_t columns) {
  impl_.Write(columns);
}

} // namespace libpq_utils::internal

void PGConnClose::operator()(PGconn* conn) const {
  PQfinish(conn);
}

Result<PGConn> PGConn::Connect(const std::string& conn_str,
                               CoarseTimePoint deadline,
                               bool simple_query_protocol,
                               const std::string& explicit_conn_str_for_log,
                               const std::function<bool()>& should_stop) {
  PGConnPtr result;
  ConnStatusType status;
  const auto& conn_str_for_log = explicit_conn_str_for_log.empty()
      ? conn_str
      : explicit_conn_str_for_log;
  CoarseBackoffWaiter waiter(deadline, std::chrono::milliseconds(kDefaultMaxWaitDelayMs));
  auto start = CoarseMonoClock::now();
  if (waiter.ExpiredNow()) {
    return STATUS_FORMAT(
        TimedOut, "Reached deadline before attempting connection: $0", conn_str_for_log);
  }
  do {
    result = PGConnPtr(PQconnectdb(conn_str.c_str()));
    if (!result) {
      return STATUS(NetworkError, "Failed to connect to DB");
    }
    status = PQstatus(result.get());
    if (status == CONNECTION_OK) {
      VLOG(1) << "Connected to PG (" << conn_str_for_log
              << "), time taken: " << MonoDelta(CoarseMonoClock::Now() - start);
      return PGConn(std::move(result), simple_query_protocol);
    }
    if (status == CONNECTION_BAD) {
      auto msg = GetPQErrorMessage(result.get());
      if ((msg.ends_with("\" does not exist") &&
          msg.find("FATAL:  database \"") != std::string::npos) ||
          msg.find("authentication failed for user") != std::string::npos) {
        // If the database does not exist or password authentication failed, we do not retry.
        break;
      }
    }
    // Stop retrying if the caller is going away (e.g. server shutdown); otherwise a doomed
    // connection would keep retrying until the deadline, blocking shutdown.
    if (should_stop && should_stop()) {
      break;
    }
  } while (waiter.Wait());
  const MonoDelta duration(CoarseMonoClock::now() - start);
  const auto msg = status == CONNECTION_BAD
      ? GetPQErrorMessage(result.get())
      : std::string();
  LOG(INFO) << "Connect with \"" << conn_str_for_log << "\" failed: "
            << (msg.empty() ? AsString(status) : msg) << ", time taken: " << duration;
  return STATUS(NetworkError,
                Format("Connect failed: $0, passed: $1", msg, duration),
                AuxilaryMessage(msg));
}

PGConn::PGConn(PGConnPtr ptr, bool simple_query_protocol)
    : impl_(std::move(ptr)), simple_query_protocol_(simple_query_protocol) {
}

PGConn::~PGConn() {
}

PGConn::PGConn(PGConn&& rhs)
    : impl_(std::move(rhs.impl_)), simple_query_protocol_(rhs.simple_query_protocol_) {
}

PGConn& PGConn::operator=(PGConn&& rhs) {
  impl_ = std::move(rhs.impl_);
  simple_query_protocol_ = rhs.simple_query_protocol_;
  return *this;
}

void PGResultClear::operator()(PGresult* result) const {
  PQclear(result);
}

void PGConn::Reset() {
  PQreset(impl_.get());
}

Status PGConn::Execute(
    const std::string& command, bool show_query_in_error, bool ignore_empty_query) {
  VLOG(1) << __func__ << " " << command;
  SCOPED_WAIT_STATUS(WaitForInternalYSQLQueryCompletion);
  PGResultPtr res(PQexec(impl_.get(), command.c_str()));
  auto status = PQresultStatus(res.get());
  if (ExecStatusType::PGRES_COMMAND_OK != status &&
      !(ignore_empty_query && ExecStatusType::PGRES_EMPTY_QUERY == status)) {
    if (status == ExecStatusType::PGRES_TUPLES_OK) {
      return STATUS_FORMAT(IllegalState,
                           "Tuples received in Execute$0",
                           show_query_in_error ? Format(" of '$0'", command) : "");
    }
    auto msg = GetPQErrorMessage(res.get());
    return STATUS(NetworkError,
                  Format("Execute$0 failed: $1, message: $2",
                         show_query_in_error ? Format(" of '$0'", command) : "",
                         status,
                         msg),
                  Slice() /* msg2 */,
                  PgsqlError(GetSqlState(res.get()))).CloneAndAddErrorCode(AuxilaryMessage(msg));
  }
  return Status::OK();
}

ConnStatusType PGConn::ConnStatus() {
  return PQstatus(impl_.get());
}

bool PGConn::IsBusy() {
  static constexpr int kIsBusy = 1;
  return PQisBusy(impl_.get()) == kIsBusy;
}

Result<PGResultPtr> PGConn::Fetch(
    const std::string& command, std::optional<PGResultFormat> data_format,
    const std::vector<const char*>& params) {
  VLOG(1) << __func__ << " " << command;
  SCOPED_WAIT_STATUS(WaitForInternalYSQLQueryCompletion);
  if (simple_query_protocol_) {
    DCHECK(!data_format) << "data_format cannot be specified with simple query protocol";
    DCHECK(params.empty()) << "Parameters passed but connection uses simple query protocol";
    return CheckResult(PGResultPtr(PQexec(impl_.get(), command.c_str())), command);
  }
  auto format = data_format.value_or(PGResultFormat::kBinary);
  return CheckResult(
      PGResultPtr(PQexecParams(
          impl_.get(), command.c_str(), static_cast<int>(params.size()), nullptr,
          params.data(), nullptr, nullptr, static_cast<int>(format))),
      command);
}

Status PGConn::Prepare(const std::string& stmt_name, const std::string& query) {
  VLOG(1) << __func__ << " " << stmt_name << ": " << query;
  SCOPED_WAIT_STATUS(WaitForInternalYSQLQueryCompletion);
  PGResultPtr res(PQprepare(impl_.get(), stmt_name.c_str(), query.c_str(), 0, nullptr));
  auto status = PQresultStatus(res.get());
  if (status != ExecStatusType::PGRES_COMMAND_OK) {
    auto msg = GetPQErrorMessage(res.get());
    return STATUS(NetworkError,
                  Format("Prepare '$0' failed: $1, message: $2", query, status, msg),
                  Slice() /* msg2 */,
                  PgsqlError(GetSqlState(res.get()))).CloneAndAddErrorCode(AuxilaryMessage(msg));
  }
  return Status::OK();
}

Result<PGResultPtr> PGConn::FetchPrepared(
    const std::string& stmt_name, const std::vector<const char*>& params) {
  VLOG(1) << __func__ << " " << stmt_name;
  SCOPED_WAIT_STATUS(WaitForInternalYSQLQueryCompletion);
  return CheckResult(
      PGResultPtr(PQexecPrepared(
          impl_.get(), stmt_name.c_str(), static_cast<int>(params.size()), params.data(), nullptr,
          nullptr, static_cast<int>(PGResultFormat::kBinary))),
      stmt_name);
}

Result<PGResultPtr> PGConn::FetchMatrix(const std::string& command, int rows, int columns) {
  auto res = VERIFY_RESULT(Fetch(command));

  auto fetched_columns = PQnfields(res.get());
  if (fetched_columns != columns) {
    return STATUS_FORMAT(
        RuntimeError, "Fetched $0 columns, while $1 expected", fetched_columns, columns);
  }

  auto fetched_rows = PQntuples(res.get());
  if (fetched_rows != rows) {
    return STATUS_FORMAT(
        RuntimeError, "Fetched $0 rows, while $1 expected", fetched_rows, rows);
  }

  return res;
}

Result<std::string> PGConn::FetchRowAsString(const std::string& command, const std::string& sep) {
  auto res = VERIFY_RESULT(Fetch(command));

  auto fetched_rows = PQntuples(res.get());
  if (fetched_rows != 1) {
    return STATUS_FORMAT(
        RuntimeError, "Fetched $0 rows, while 1 expected", fetched_rows);
  }

  return RowToString(res.get(), 0, sep);
}

Result<std::string> ResultAsString(
    PGresult* res, const std::string& column_sep, const std::string& row_sep) {
  std::string result;
  auto fetched_rows = PQntuples(res);
  for (int i = 0; i != fetched_rows; ++i) {
    if (i) {
      result += row_sep;
    }
    result += VERIFY_RESULT(RowToString(res, i, column_sep));
  }

  return result;
}

Result<std::string> PGConn::FetchAllAsString(
    const std::string& command, const std::string& column_sep, const std::string& row_sep) {
  return ResultAsString(VERIFY_RESULT(Fetch(command)).get(), column_sep, row_sep);
}

Status PGConn::StartTransaction(IsolationLevel isolation_level) {
  return isolation_level == IsolationLevel::NON_TRANSACTIONAL
      ? Status::OK() :
      ExecuteFormat(
          "START TRANSACTION ISOLATION LEVEL $0",
          VERIFY_RESULT(ToPgTxnIsolationLevel(isolation_level)));
}

Status PGConn::CommitTransaction() {
  return Execute("COMMIT");
}

Status PGConn::RollbackTransaction() {
  return Execute("ROLLBACK");
}

Status PGConn::TestFailDdl(const std::string& ddl_to_fail) {
  RETURN_NOT_OK(Execute("SET yb_test_fail_next_ddl=1"));
  Status s = Execute(ddl_to_fail);
  if (s.ok()) {
    return STATUS_FORMAT(InternalError,
                         "DDL '$0' should have failed, we explicitly instructed it to!",
                         ddl_to_fail);
  }
  std::string msg = reinterpret_cast<const char*>(s.message().data());
  if (msg.find("Failed DDL operation as requested") != std::string::npos) {
    return Status::OK();
  }
  // Unexpected error.
  return s;
}

Result<bool> PGConn::HasIndexScan(const std::string& query) {
  return VERIFY_RESULT(HasScanType(query, "Index")) ||
         VERIFY_RESULT(HasScanType(query, "Index Only"));
}

Result<bool> PGConn::HasScanType(const std::string& query, const std::string expected_scan_type) {
  const auto rows = VERIFY_RESULT(FetchRows<std::string>(Format("EXPLAIN $0", query)));
  const auto search = Format("$0 Scan", expected_scan_type);
  for (const auto& row : rows) {
    if (row.find(search) != std::string::npos) {
      return true;
    }
  }
  return false;
}

Status PGConn::DoCopyFromStdin(
    std::string_view table, const CopyOptions& options, const ControllerReceiver& receiver) {
  if (!copy_buffer_) {
    copy_buffer_ = std::make_unique<CopyBuffer>();
  }
  libpq_utils::internal::CopyController controller{
      impl_.get(), std::span{*copy_buffer_}, table, options};
  receiver(controller);
  return controller.Finalize();
}

Result<std::string> ToString(const PGresult* result, int row, int column) {
  if (PQgetisnull(result, row, column)) {
    return "NULL";
  }

  auto type = PQftype(result, column);
  switch (type) {
    case BOOLOID:
      return AsString(VERIFY_RESULT(GetValue<bool>(result, row, column)));
    case INT8OID:
      return AsString(VERIFY_RESULT(GetValue<int64_t>(result, row, column)));
    case INT2OID:
      return AsString(VERIFY_RESULT(GetValue<int16_t>(result, row, column)));
    case INT4OID:
      return AsString(VERIFY_RESULT(GetValue<int32_t>(result, row, column)));
    case FLOAT4OID:
      return AsString(VERIFY_RESULT(GetValue<float>(result, row, column)));
    case FLOAT8OID:
      return AsString(VERIFY_RESULT(GetValue<double>(result, row, column)));
    case NAMEOID: [[fallthrough]];
    case TEXTOID: [[fallthrough]];
    case BPCHAROID: [[fallthrough]];
    case VARCHAROID: [[fallthrough]];
    case JSONOID: [[fallthrough]];
    case CSTRINGOID:
      return VERIFY_RESULT(GetValue<std::string>(result, row, column));
    case OIDOID:
      return AsString(VERIFY_RESULT(GetValue<PGOid>(result, row, column)));
    case UUIDOID:
      return AsString(VERIFY_RESULT(GetValue<Uuid>(result, row, column)));
    case TIMESTAMPOID: [[fallthrough]];
    case TIMESTAMPTZOID:
      return AsString(VERIFY_RESULT(GetValue<MonoDelta>(result, row, column)));
    case VECTOROID:
      return AsString(VERIFY_RESULT(GetValue<std::vector<float>>(result, row, column)));
  }
  return Format("Type not supported: $0", type);
}

int PGConn::BackendPID() const {
  return PQbackendPID(impl_.get());
}

// Escape a string for use as a SQL string literal, i.e. a value that appears in a SQL statement
// like `SELECT * FROM t WHERE name = '<escaped>'`.  Single quotes are doubled and, when the input
// contains backslashes, E'...' (escape string) syntax is used so that backslash sequences are
// interpreted correctly regardless of the standard_conforming_strings setting.
// Examples:
// - `this->'\<-this` -> `E'this->''\\<-this'`
// - `this->'<-this` -> `'this->''<-this'`
//
// This should behave like `PQescapeLiteral` except that it doesn't need an
// existing connection passed in.
std::string PqEscapeLiteral(const std::string& input) {
  bool has_backslashes = input.find('\\') != std::string::npos;
  std::string output = input;
  if (has_backslashes) {
    boost::algorithm::replace_all(output, "\\", "\\\\");
    boost::algorithm::replace_all(output, "'", "''");
    output.insert(0, "E'");
  } else {
    boost::algorithm::replace_all(output, "'", "''");
    output.insert(0, 1, '\'');
  }
  output.push_back('\'');
  return output;
}

// Escape a string for use as a SQL identifier, i.e. a database, table, column, or role name that
// appears in a SQL statement like `CREATE DATABASE "<escaped>"`.  Double quotes within the input
// are doubled; the result is wrapped in double quotes.
// Example: `this->"\<-this` -> `"this->""\<-this"`
//
// This should behave like `PQescapeIdentifier` except that it doesn't need an existing connection
// passed in.
std::string PqEscapeIdentifier(const std::string& input) {
  std::string output = input;
  // Escape certain characters.
  boost::algorithm::replace_all(output, "\"", "\"\"");
  // Quote.
  output.insert(0, 1, '"');
  output.push_back('"');
  return output;
}

// Escape a value for use in a libpq connection string (e.g. to make a
// libpq connection to a database named `this->'\<-this`, use
// `dbname='this->\'\\<-this'`).
std::string PqEscapeStringConn(const std::string& input) {
  std::string output = input;
  boost::algorithm::replace_all(output, "\\", "\\\\");
  boost::algorithm::replace_all(output, "'", "\\'");
  output.insert(0, 1, '\'');
  output.push_back('\'');
  return output;
}

std::string PqDbNameConnStr(const std::string& db_name) {
  return "dbname=" + PqEscapeStringConn(db_name);
}

PGConnBuilder::PGConnBuilder(const PGConnSettings& settings)
    : conn_str_(BuildConnectionString(settings)),
      conn_str_for_log_(BuildConnectionString(settings, true /* mask_password */)),
      connect_timeout_(settings.connect_timeout),
      should_stop_(settings.should_stop) {
}

Result<PGConn> PGConnBuilder::Connect(bool simple_query_protocol) const {
  auto conn_str = conn_str_;
  auto conn_str_for_log = conn_str_for_log_;
  // Capture the traceparent at connect time, not at builder-construction time: a stored
  // builder can outlive the trace that was active when it was built.
  const auto traceparent = dist_trace::GetActiveTraceparent();
  if (!traceparent.empty()) {
    const auto param = Format(" yb_dist_traceparent=$0", PqEscapeStringConn(traceparent));
    conn_str += param;
    conn_str_for_log += param;
  }
  // If connect_timeout is specified, also set it as the total deadline among connection attempts
  // because that is likely what the caller intended.  There is logic in connectDBComplete to make
  // connect_timeout of 1 effectively mean 2, but don't bother with that conversion for this
  // deadline since the caller likely intended a deadline of 1.
  if (connect_timeout_) {
    const auto deadline = CoarseMonoClock::Now() + MonoDelta::FromSeconds(connect_timeout_);
    return PGConn::Connect(
        conn_str, deadline, simple_query_protocol, conn_str_for_log, should_stop_);
  }
  return PGConn::Connect(conn_str, simple_query_protocol, conn_str_for_log, should_stop_);
}

Result<PGConn> Execute(Result<PGConn> connection, const std::string& query) {
  if (connection.ok()) {
    RETURN_NOT_OK((*connection).Execute(query));
  }
  return connection;
}

Result<PGConn> SetHighPriTxn(Result<PGConn> connection) {
  return Execute(std::move(connection), "SET yb_transaction_priority_lower_bound=0.5");
}

Result<PGConn> SetLowPriTxn(Result<PGConn> connection) {
  return Execute(std::move(connection), "SET yb_transaction_priority_upper_bound=0.4");
}

Status SetDefaultTransactionIsolation(PGConn& conn, IsolationLevel isolation_level) {
  return conn.Execute(VERIFY_RESULT(SetDefaultTransactionIsolationQuery(isolation_level)));
}

Result<PGConn> SetDefaultTransactionIsolation(
    Result<PGConn> connection, IsolationLevel isolation_level) {
  return Execute(
      std::move(connection), VERIFY_RESULT(SetDefaultTransactionIsolationQuery(isolation_level)));
}

Result<IsolationLevel> EffectiveIsolationLevel(PGConn* conn) {
  return FromPgTxnIsolationLevel(VERIFY_RESULT(conn->FetchRow<std::string>(
      "SELECT yb_get_effective_transaction_isolation_level()")));
}

Status SetMaxBatchSize(PGConn* conn, size_t max_batch_size) {
  return conn->ExecuteFormat("SET ysql_session_max_batch_size = $0", max_batch_size);
}

PGConnPerf::PGConnPerf(yb::pgwrapper::PGConn* conn)
    : process_("perf", PerfArguments(conn->BackendPID())) {

  CHECK_OK(process_.Start());
}

PGConnPerf::~PGConnPerf() {
  CHECK_OK(process_.Kill(SIGINT));
  CHECK_OK(process_.Wait());
}

PGConnBuilder CreateInternalPGConnBuilder(
    const HostPort& pgsql_proxy_bind_address, const std::string& database_name,
    std::string_view user, uint64_t postgres_auth_key,
    const std::optional<CoarseTimePoint>& deadline,
    std::string_view yb_internal_conn_kind,
    std::function<bool()> should_stop) {
  size_t connect_timeout = 0;
  if (deadline && *deadline != CoarseTimePoint::max()) {
    // By default, connect_timeout is 0, meaning infinite. 1 is automatically converted to 2, so set
    // it to at least 2 in the first place. See connectDBComplete.
    connect_timeout = static_cast<size_t>(
        std::max(2, static_cast<int>(ToSeconds(*deadline - CoarseMonoClock::Now()))));
  }

  // Note that the plain password in the connection string will be sent over the wire, but since
  // it only goes over a unix-domain socket, there should be no eavesdropping/tampering issues.
  return PGConnBuilder(
      {.host = PgDeriveSocketDir(pgsql_proxy_bind_address),
       .port = pgsql_proxy_bind_address.port(),
       .dbname = database_name,
       .user = std::string(user),
       .password = UInt64ToString(postgres_auth_key),
       .connect_timeout = connect_timeout,
       .yb_internal_conn_kind = std::string(yb_internal_conn_kind),
       .should_stop = std::move(should_stop)});
}

Result<bool> TryTerminateBackendWithRunningQuery(
    PGConn& conn, int backend_pid, uint32_t min_query_running_time_msecs) {
  return conn.FetchRow<bool>(
      Format(
          "SELECT COUNT(pg_terminate_backend(pid)) > 0 FROM pg_stat_activity WHERE " \
          "pid=$0 AND state='active' AND query_start < NOW() - interval '$1 msec'",
          backend_pid, min_query_running_time_msecs));
}

Status WaitForListenNotifyBootstrap(
    const std::function<Result<PGConn>()>& connect_to_yb_system, MonoDelta timeout) {
  const auto query = Format(
      "SELECT EXISTS(SELECT 1 FROM pg_publication WHERE pubname = '$0')",
      master::kPgYbNotificationsPublicationName);
  // A failed connect or query means yb_system is not up yet.
  return LoggedWaitFor([&connect_to_yb_system, &query]() -> Result<bool> {
    auto conn = connect_to_yb_system();
    if (!conn.ok()) {
      return false;
    }
    auto exists = conn->FetchRow<bool>(query);
    return exists.ok() && *exists;
  }, timeout, "LISTEN/NOTIFY bootstrap to finish");
}

} // namespace yb::pgwrapper
