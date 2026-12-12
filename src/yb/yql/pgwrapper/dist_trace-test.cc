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

#include <algorithm>
#include <chrono>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include <google/protobuf/empty.pb.h>
#include <gtest/gtest.h>

#include "opentelemetry/sdk/common/global_log_handler.h"
#include "opentelemetry/trace/scope.h"
#include "opentelemetry/trace/tracer.h"
#include "opentelemetry/proto/collector/trace/v1/trace_service.pb.h"

#include "yb/common/ddl_mode-test-util.h"

#include "yb/rpc/messenger.h"
#include "yb/rpc/proxy.h"
#include "yb/rpc/remote_method.h"
#include "yb/rpc/rpc_controller.h"
#include "yb/server/webserver.h"
#include "yb/tserver/pg_shared_mem_trace.h"
#include "yb/gutil/strings/escaping.h"
#include "yb/util/backoff_waiter.h"
#include "yb/util/dist_trace.h"
#include "yb/util/dist_trace_test_util.h"
#include "yb/util/enums.h"
#include "yb/util/format.h"
#include "yb/util/logging_test_util.h"
#include "yb/util/net/sockaddr.h"
#include "yb/util/net/socket.h"
#include "yb/util/random_util.h"
#include "yb/util/scope_exit.h"
#include "yb/util/status.h"
#include "yb/util/status_format.h"
#include "yb/util/strongly_typed_bool.h"
#include "yb/util/test_util.h"
#include "yb/util/tsan_util.h"

#include "yb/yql/pgwrapper/libpq_test_base.h"
#include "yb/yql/pgwrapper/libpq_utils.h"
#include "yb/yql/pgwrapper/pg_test_utils.h"

DECLARE_string(otel_collector_traces_endpoint);
DECLARE_string(otel_internal_log_level);
DECLARE_int32(ysql_yb_otel_log_throttle_interval_secs);
DECLARE_uint32(otel_batch_max_queue_size);
DECLARE_uint32(otel_batch_schedule_delay_ms);
DECLARE_uint32(otel_batch_max_export_batch_size);
METRIC_DECLARE_counter(handler_latency_yb_master_MasterDdl_ReleaseObjectLocksGlobal);

namespace yb::pgwrapper {

namespace {

namespace otlp = opentelemetry::proto::collector::trace::v1;
namespace otlp_common = opentelemetry::proto::common::v1;
namespace otlp_resource = opentelemetry::proto::resource::v1;
namespace otlp_trace = opentelemetry::proto::trace::v1;

static constexpr auto kOtelBatchMaxQueueSize = 4096;
static constexpr auto kOtelBatchMaxExportBatchSize = 512;
static constexpr auto kOtelBatchScheduleDelayMs = 100;
// Pinned at cluster start so TestLostMessageLockReleaseNotTraced can compute the acquire deadline.
static constexpr auto kPgClientExtraTimeoutMs = 2000;
static const auto kSharedMemoryPerformSpanName =
    tserver::GetSharedMemSpanName(tserver::PgSharedExchangeReqType::PERFORM);
static const auto kSharedMemoryObjectLockSpanName =
    tserver::GetSharedMemSpanName(tserver::PgSharedExchangeReqType::ACQUIRE_OBJECT_LOCK);

YB_DEFINE_ENUM(QueryExecMode, (kFetch)(kExecute));
YB_STRONGLY_TYPED_BOOL(IsUtility);
YB_DEFINE_ENUM(SpanType,
    (kRoot)(kParse)(kRewrite)(kExecute)(kPlan)(kCommit)(kAbort)
    (kExtParse)(kExtBind)(kExtExecute)(kExtSync)(kExtDescribe)(kExtFlush));

struct ExpectedSpan {
  SpanType type;
  size_t count;
};

struct TraceparentInfo {
  std::string full;
  std::string trace_id;
  std::string span_id;
};

struct TestQuery {
  QueryExecMode mode;
  IsUtility is_utility;
  std::string sql;
  std::vector<ExpectedSpan> expected_spans;
};

struct Span {
  std::string service_name;
  std::string op_name;
  std::string query_text;
  std::string trace_id;
  std::string parent_span_id;
  std::string span_id;
  int64_t db_id = 0;
  int64_t user_id = 0;
  std::string status_message;
  int status_code = otlp_trace::Status::STATUS_CODE_UNSET;
  std::unordered_map<std::string, std::string> str_attrs;
  std::unordered_map<std::string, int64_t> int_attrs;
  std::unordered_map<std::string, bool> bool_attrs;
  uint64_t start_nanos = 0;
  uint64_t end_nanos = 0;
  int kind = otlp_trace::Span::SPAN_KIND_UNSPECIFIED;

  bool operator<(const Span& other) const {
    return std::tie(op_name, service_name, query_text, trace_id, db_id, user_id) <
           std::tie(other.op_name, other.service_name, other.query_text,
                    other.trace_id, other.db_id, other.user_id);
  }
};

struct Trace {
  std::string trace_id;
  std::string query_text;
  std::vector<Span> spans;
};

// trace_id -> Trace
using TraceMap = std::unordered_map<std::string, Trace>;

std::string FindStringAttribute(
    const google::protobuf::RepeatedPtrField<otlp_common::KeyValue>& attributes,
    std::string_view key) {
  for (const auto& attr : attributes) {
    if (attr.key() == key && attr.value().has_string_value()) {
      return attr.value().string_value();
    }
  }
  return {};
}

int64_t FindIntAttribute(
    const google::protobuf::RepeatedPtrField<otlp_common::KeyValue>& attributes,
    std::string_view key) {
  for (const auto& attr : attributes) {
    if (attr.key() == key && attr.value().has_int_value()) {
      return attr.value().int_value();
    }
  }
  return 0;
}

using strings::b2a_hex;

std::string RandomHexString(int num_bytes) {
  std::string result;
  result.reserve(num_bytes * 2);
  for (int i = 0; i < num_bytes; i++) {
    char buf[3];
    snprintf(buf, sizeof(buf), "%02x", RandomUniformInt<int>(0, 255));
    result.append(buf);
  }
  return result;
}

TraceparentInfo GenerateTraceparentWithFlags(std::string_view flags) {
  auto trace_id = RandomHexString(16);
  auto parent_id = RandomHexString(8);
  return {
      .full = Format("00-$0-$1-$2", trace_id, parent_id, flags),
      .trace_id = trace_id,
      .span_id = parent_id,
  };
}

TraceparentInfo GenerateTraceparent() {
  return GenerateTraceparentWithFlags("01");
}

// Minimal wire-protocol client for what libpq cannot send: an Execute with a row limit, which
// suspends the portal so later Execute+Sync cycles run without a Bind.
class RawPgConn {
 public:
  Status Connect(const HostPort& host_port, const std::string& user, const std::string& db) {
    auto endpoint = VERIFY_RESULT(ParseEndpoint(host_port.ToString(), 0));
    RETURN_NOT_OK(socket_.Init(0));
    RETURN_NOT_OK(socket_.Connect(endpoint));
    std::string body;
    AppendInt32(&body, 3 << 16);  // protocol 3.0
    AppendCString(&body, "user");
    AppendCString(&body, user);
    AppendCString(&body, "database");
    AppendCString(&body, db);
    body.push_back(0);
    RETURN_NOT_OK(Send(0, body));
    return ReadUntilReadyForQuery();
  }

  Status SimpleQuery(const std::string& sql) {
    std::string body;
    AppendCString(&body, sql);
    RETURN_NOT_OK(Send('Q', body));
    return ReadUntilReadyForQuery();
  }

  Status Parse(const std::string& stmt, const std::string& query) {
    std::string body;
    AppendCString(&body, stmt);
    AppendCString(&body, query);
    AppendInt16(&body, 0);  // no parameter types
    RETURN_NOT_OK(Send('P', body));
    RETURN_NOT_OK(Send('S', ""));
    return ReadUntilReadyForQuery();
  }

  Status BindExecute(const std::string& portal, const std::string& stmt, int32_t max_rows) {
    std::string body;
    AppendCString(&body, portal);
    AppendCString(&body, stmt);
    AppendInt16(&body, 0);  // no parameter format codes
    AppendInt16(&body, 0);  // no parameters
    AppendInt16(&body, 0);  // no result format codes
    RETURN_NOT_OK(Send('B', body));
    return Execute(portal, max_rows);
  }

  Status Execute(const std::string& portal, int32_t max_rows) {
    std::string body;
    AppendCString(&body, portal);
    AppendInt32(&body, max_rows);
    RETURN_NOT_OK(Send('E', body));
    RETURN_NOT_OK(Send('S', ""));
    return ReadUntilReadyForQuery();
  }

 private:
  static void AppendInt32(std::string* out, int32_t value) {
    for (int shift = 24; shift >= 0; shift -= 8) {
      out->push_back(static_cast<char>((value >> shift) & 0xff));
    }
  }

  static void AppendInt16(std::string* out, int16_t value) {
    out->push_back(static_cast<char>((value >> 8) & 0xff));
    out->push_back(static_cast<char>(value & 0xff));
  }

  static void AppendCString(std::string* out, const std::string& value) {
    out->append(value);
    out->push_back(0);
  }

  static int32_t ReadInt32(const uint8_t* buf) {
    return (buf[0] << 24) | (buf[1] << 16) | (buf[2] << 8) | buf[3];
  }

  MonoTime Deadline() const { return MonoTime::NowPlus(30s * kTimeMultiplier); }

  // type 0 is the startup message, which has no type byte.
  Status Send(char type, const std::string& body) {
    std::string msg;
    if (type) {
      msg.push_back(type);
    }
    AppendInt32(&msg, narrow_cast<int32_t>(body.size() + 4));
    msg += body;
    return socket_.BlockingWrite(
        pointer_cast<const uint8_t*>(msg.data()), msg.size(), Deadline());
  }

  Status ReadUntilReadyForQuery() {
    for (;;) {
      uint8_t header[5];
      RETURN_NOT_OK(socket_.BlockingRecv(header, sizeof(header), Deadline()));
      std::string body(ReadInt32(header + 1) - 4, 0);
      if (!body.empty()) {
        RETURN_NOT_OK(socket_.BlockingRecv(
            pointer_cast<uint8_t*>(body.data()), body.size(), Deadline()));
      }
      switch (header[0]) {
        case 'Z':
          return Status::OK();
        case 'E':
          return STATUS_FORMAT(QLError, "Server error: $0", body);
        case 'R':
          if (ReadInt32(pointer_cast<const uint8_t*>(body.data())) != 0) {
            return STATUS(NotSupported, "Only trust authentication is supported");
          }
          break;
        default:
          break;
      }
    }
  }

  Socket socket_;
};

class OtlpHttpCollector {
  // All executor node span names produced by YbGetExecNodeSpanName() in execProcnode.c.
  // These have variable counts depending on row cardinality and are filtered out during
  // span verification; they are tested separately via HasSpanWithName.
  static inline const std::unordered_set<std::string_view> kExecutorNodeSpanNames = {
      "Result", "ProjectSet", "Insert", "Update", "Delete", "Merge",
      "Append", "Merge Append", "Recursive Union",
      "Seq Scan", "Sample Scan", "Index Scan", "Index Only Scan",
      "Bitmap Heap Scan", "YB Bitmap Table Scan",
      "Tid Scan", "Tid Range Scan", "Subquery Scan", "Function Scan",
      "Table Function Scan", "Values Scan", "CTE Scan", "Named Tuplestore Scan",
      "WorkTable Scan", "YB Foreign Scan", "Foreign Scan", "Foreign Insert",
      "Foreign Update", "Foreign Delete", "Custom Scan",
      "Nested Loop", "YB Batched Nested Loop", "Merge Join", "Hash Join",
      "Materialize", "Memoize", "Sort", "Incremental Sort", "Group",
      "Aggregate", "WindowAgg", "Unique", "Gather", "Gather Merge",
      "SetOp", "LockRows", "Limit",
  };

  static bool ShouldIgnoreForQuerySpanComparison(const Span& span) {
    return kExecutorNodeSpanNames.contains(span.op_name) ||
           span.op_name.starts_with("shmem ") ||
           span.op_name.starts_with("rpc ");
  }

 public:
  Status Start() {
    WebserverOptions opts;
    opts.port = 0;
    opts.bind_interface = "0.0.0.0";
    server_ = std::make_unique<Webserver>(opts, "DistTraceTestCollector");
    server_->RegisterPathHandler(
        "/v1/traces", "OTLP traces",
        [this](const Webserver::WebRequest& req, Webserver::WebResponse* resp) {
          HandleTraceRequest(req, resp);
        });
    RETURN_NOT_OK(server_->Start());

    std::vector<Endpoint> addrs;
    RETURN_NOT_OK(server_->GetBoundAddresses(&addrs));
    if (addrs.size() != 1) {
      return STATUS_FORMAT(
          IllegalState, "Expected a single bound OTLP collector address, got $0", addrs.size());
    }
    endpoint_ = yb::ToString(addrs.front());
    return Status::OK();
  }

  std::string Url() const {
    return Format("http://$0/v1/traces", endpoint_);
  }

  Status VerifySpansMatch(const Trace& actual, const Trace& expected) const {
    // Filter out auxiliary spans before comparing the core query trace. Executor node
    // spans have variable row-count-dependent cardinality, and shared-memory request
    // spans are covered by dedicated tests below.
    std::vector<Span> filtered_actual;
    std::copy_if(actual.spans.begin(), actual.spans.end(),
                 std::back_inserter(filtered_actual),
                 [](const Span& span) { return !ShouldIgnoreForQuerySpanComparison(span); });

    SCHECK_EQ(filtered_actual.size(), expected.spans.size(), IllegalState,
        Format("Span count mismatch for query '$0': expected $1, got $2",
               expected.query_text, expected.spans.size(), filtered_actual.size()));

    auto get_sorted_op_names = [](const std::vector<Span>& spans) {
      std::vector<std::string> names;
      names.reserve(spans.size());
      for (const auto& s : spans) {
        names.push_back(s.op_name);
      }
      std::sort(names.begin(), names.end());
      return names;
    };

    auto actual_names = get_sorted_op_names(filtered_actual);
    auto expected_names = get_sorted_op_names(expected.spans);

    for (size_t i = 0; i < actual_names.size(); ++i) {
      SCHECK_EQ(actual_names[i], expected_names[i], IllegalState,
          Format("Span mismatch at index $0 for query '$1': expected '$2', got '$3'",
                 i, expected.query_text, expected_names[i], actual_names[i]));
    }
    return Status::OK();
  }

  Status VerifyAgainstCollectorTraces(const std::vector<Trace>& expected_traces)
      EXCLUDES(mutex_) {
    RETURN_NOT_OK(WaitFor(
        [this, &expected_traces]() -> Result<bool> {
          std::lock_guard lock(mutex_);
          for (const auto& expected : expected_traces) {
            auto it = traces_.find(expected.trace_id);
            if (it == traces_.end()) return false;
            auto comparable_count = std::count_if(
                it->second.spans.begin(), it->second.spans.end(),
                [](const Span& span) { return !ShouldIgnoreForQuerySpanComparison(span); });
            if (comparable_count < static_cast<int64_t>(expected.spans.size())) {
              return false;
            }
          }
          return true;
        },
        kOtelBatchScheduleDelayMs * kTimeMultiplier * 50ms,
        "Expected traces to be collected"));

    std::lock_guard lock(mutex_);
    for (const auto& expected : expected_traces) {
      auto it = traces_.find(expected.trace_id);

      SCHECK(it != traces_.end(), IllegalState,
          Format("Trace not found for query '$0'", expected.query_text));

      RETURN_NOT_OK(VerifySpansMatch(it->second, expected));
    }

    return Status::OK();
  }

  void ClearTraces() EXCLUDES(mutex_) {
    SleepFor(kOtelBatchScheduleDelayMs * kTimeMultiplier * 5ms);
    std::lock_guard lock(mutex_);
    traces_.clear();
  }

  Status VerifyNoTracesEmitted() const EXCLUDES(mutex_) {
    SleepFor(kOtelBatchScheduleDelayMs * kTimeMultiplier * 2ms);
    std::lock_guard lock(mutex_);
    SCHECK(traces_.empty(), IllegalState,
        Format("Expected no traces, but found $0", traces_.size()));
    return Status::OK();
  }

  Status VerifyTraceContainsOpName(
      std::string_view trace_id, std::string_view span_op_name) const EXCLUDES(mutex_) {
    return WaitFor(
        [this, trace_id, span_op_name]() -> Result<bool> {
          std::lock_guard lock(mutex_);
          auto it = traces_.find(std::string(trace_id));
          if (it == traces_.end()) {
            return false;
          }
          for (const auto& span : it->second.spans) {
            if (span.op_name == span_op_name) {
              return true;
            }
          }
          return false;
        },
        kOtelBatchScheduleDelayMs * kTimeMultiplier * 30ms,
        Format("Span '$0' to appear in trace '$1'", span_op_name, trace_id));
  }

  bool HasSpanWithName(const std::string& trace_id, std::string_view span_name) const
      EXCLUDES(mutex_) {
    std::lock_guard lock(mutex_);
    auto it = traces_.find(trace_id);
    if (it == traces_.end()) return false;
    for (const auto& span : it->second.spans) {
      if (span.op_name == span_name) return true;
    }
    return false;
  }

  // Records the spans of each request, and answers HTTP 503 to requests from this service only.
  // Webserver sends no other error code.
  void FailExportsFrom(std::string service_name) EXCLUDES(mutex_) {
    std::lock_guard lock(mutex_);
    failing_service_ = std::move(service_name);
  }

  size_t CountSpansFromService(std::string_view service_name) const EXCLUDES(mutex_) {
    std::lock_guard lock(mutex_);
    size_t count = 0;
    for (const auto& [_, trace] : traces_) {
      count += std::count_if(trace.spans.begin(), trace.spans.end(),
          [service_name](const Span& span) { return span.service_name == service_name; });
    }
    return count;
  }

  bool HasSpanFromService(const std::string& trace_id, std::string_view service_name) const
      EXCLUDES(mutex_) {
    std::lock_guard lock(mutex_);
    auto it = traces_.find(trace_id);
    return it != traces_.end() &&
           std::any_of(it->second.spans.begin(), it->second.spans.end(),
               [service_name](const Span& span) { return span.service_name == service_name; });
  }

  bool HasSpanWithNamePrefix(const std::string& trace_id, std::string_view prefix) const
      EXCLUDES(mutex_) {
    std::lock_guard lock(mutex_);
    auto it = traces_.find(trace_id);
    if (it == traces_.end()) return false;
    for (const auto& span : it->second.spans) {
      if (span.op_name.starts_with(prefix)) return true;
    }
    return false;
  }

  bool HasSpanWithNamePrefixAndStatusMessage(
      std::string_view prefix, std::string_view status_message) const EXCLUDES(mutex_) {
    std::lock_guard lock(mutex_);
    for (const auto& [_, trace] : traces_) {
      for (const auto& span : trace.spans) {
        if (span.op_name.starts_with(prefix) &&
            span.status_message.find(status_message) != std::string_view::npos) {
          return true;
        }
      }
    }
    return false;
  }

  // Find the first span whose name starts with span_name_prefix and return a copy.
  // Returns std::nullopt if no such span exists.
  std::optional<Span> FindSpanByNamePrefix(
      const std::string& trace_id, std::string_view span_name_prefix) const EXCLUDES(mutex_) {
    std::lock_guard lock(mutex_);
    auto it = traces_.find(trace_id);
    if (it == traces_.end()) return std::nullopt;
    for (const auto& span : it->second.spans) {
      if (span.op_name.starts_with(span_name_prefix)) {
        return span;
      }
    }
    return std::nullopt;
  }

  // Collect all spans with exactly the given name.
  std::vector<Span> FindSpansByName(
      const std::string& trace_id, std::string_view span_name) const EXCLUDES(mutex_) {
    std::lock_guard lock(mutex_);
    std::vector<Span> result;
    auto it = traces_.find(trace_id);
    if (it == traces_.end()) return result;
    for (const auto& span : it->second.spans) {
      if (span.op_name == span_name) {
        result.push_back(span);
      }
    }
    return result;
  }

  // Collect all spans whose name starts with span_name_prefix.
  std::vector<Span> FindSpansByNamePrefix(
      const std::string& trace_id, std::string_view span_name_prefix) const EXCLUDES(mutex_) {
    std::lock_guard lock(mutex_);
    std::vector<Span> result;
    auto it = traces_.find(trace_id);
    if (it == traces_.end()) return result;
    for (const auto& span : it->second.spans) {
      if (span.op_name.starts_with(span_name_prefix)) {
        result.push_back(span);
      }
    }
    return result;
  }

  std::vector<Span> FindSpansByParent(
      const std::string& trace_id, const std::string& parent_span_id) const EXCLUDES(mutex_) {
    std::lock_guard lock(mutex_);
    std::vector<Span> result;
    auto it = traces_.find(trace_id);
    if (it == traces_.end()) return result;
    for (const auto& span : it->second.spans) {
      if (span.parent_span_id == parent_span_id) {
        result.push_back(span);
      }
    }
    return result;
  }

  std::optional<Span> FindRpcSpanWithTableName(
      const std::string& trace_id, std::string_view table_name) const EXCLUDES(mutex_) {
    // Only the pggate-published Perform span; the tserver's tablet Read/Write spans carry
    // rpc.table_names too and must not satisfy this lookup.
    return FindSpanWithNamePrefixAndTableName(
        trace_id, "rpc yb.tserver.PgClientService.", table_name);
  }

  std::optional<Span> FindSpanWithNamePrefixAndTableName(
      const std::string& trace_id, std::string_view span_name_prefix,
      std::string_view table_name) const EXCLUDES(mutex_) {
    return FindSpanWithNamePrefixAndAttr(
        trace_id, span_name_prefix, "rpc.table_names",
        [table_name](const std::string& names) {
          return names.find(table_name) != std::string::npos;
        });
  }

  // First span whose name starts with span_name_prefix and whose string attribute `key` is
  // present and satisfies `match`.
  std::optional<Span> FindSpanWithNamePrefixAndAttr(
      const std::string& trace_id, std::string_view span_name_prefix, const std::string& key,
      const std::function<bool(const std::string&)>& match) const EXCLUDES(mutex_) {
    std::lock_guard lock(mutex_);
    auto it = traces_.find(trace_id);
    if (it == traces_.end()) return std::nullopt;
    for (const auto& span : it->second.spans) {
      if (!span.op_name.starts_with(span_name_prefix)) {
        continue;
      }
      auto attr_it = span.str_attrs.find(key);
      if (attr_it != span.str_attrs.end() && match(attr_it->second)) {
        return span;
      }
    }
    return std::nullopt;
  }

  std::optional<Span> FindSpanBySpanId(
      const std::string& trace_id, const std::string& span_id) const EXCLUDES(mutex_) {
    std::lock_guard lock(mutex_);
    auto it = traces_.find(trace_id);
    if (it == traces_.end()) return std::nullopt;
    for (const auto& span : it->second.spans) {
      if (span.span_id == span_id) {
        return span;
      }
    }
    return std::nullopt;
  }

  Status VerifyQueryNotTraced(std::string_view query) const EXCLUDES(mutex_) {
    SleepFor(kOtelBatchScheduleDelayMs * kTimeMultiplier * 2ms);
    std::lock_guard lock(mutex_);
    for (const auto& [_, trace] : traces_) {
      SCHECK_NE(trace.query_text, query, IllegalState,
          Format("Expected no trace for query '$0', but found $1",
                 query, trace.trace_id));
    }
    return Status::OK();
  }

  // Waits until the trace contains at least expected_count spans with the given op name.
  Status VerifySpanCountInTrace(
      std::string_view trace_id, std::string_view span_op_name, size_t expected_count) const
      EXCLUDES(mutex_) {
    return WaitFor(
        [this, trace_id, span_op_name, expected_count]() -> Result<bool> {
          std::lock_guard lock(mutex_);
          auto it = traces_.find(std::string(trace_id));
          if (it == traces_.end()) return false;
          auto count = std::count_if(
              it->second.spans.begin(), it->second.spans.end(),
              [span_op_name](const Span& s) { return s.op_name == span_op_name; });
          return static_cast<size_t>(count) >= expected_count;
        },
        kOtelBatchScheduleDelayMs * kTimeMultiplier * 30ms,
        Format("$0 '$1' span(s) in trace '$2'", expected_count, span_op_name, trace_id));
  }

  size_t CountSpansInTrace(std::string_view trace_id, std::string_view span_op_name) const
      EXCLUDES(mutex_) {
    std::lock_guard lock(mutex_);
    auto it = traces_.find(std::string(trace_id));
    if (it == traces_.end()) return 0;
    return std::count_if(
        it->second.spans.begin(), it->second.spans.end(),
        [span_op_name](const Span& s) { return s.op_name == span_op_name; });
  }

  std::vector<std::string> TraceIds() const EXCLUDES(mutex_) {
    std::lock_guard lock(mutex_);
    std::vector<std::string> ids;
    for (const auto& [trace_id, _] : traces_) {
      ids.push_back(trace_id);
    }
    return ids;
  }

  size_t NumTraces() const EXCLUDES(mutex_) {
    std::lock_guard lock(mutex_);
    return traces_.size();
  }

  // Waits for a trace whose root carries query_text; a sampled query's trace id is not known up
  // front.
  Result<Trace> WaitForTraceWithQueryText(std::string_view query_text) const EXCLUDES(mutex_) {
    Trace found;
    RETURN_NOT_OK(WaitFor(
        [this, query_text, &found]() -> Result<bool> {
          std::lock_guard lock(mutex_);
          for (const auto& [_, trace] : traces_) {
            if (trace.query_text == query_text) {
              found = trace;
              return true;
            }
          }
          return false;
        },
        kOtelBatchScheduleDelayMs * kTimeMultiplier * 30ms,
        Format("trace for query '$0'", query_text)));
    return found;
  }

  // Waits until at least expected_count traces carry query_text on their root.
  Result<std::vector<Trace>> WaitForTracesWithQueryText(
      std::string_view query_text, size_t expected_count) const EXCLUDES(mutex_) {
    std::vector<Trace> found;
    RETURN_NOT_OK(WaitFor(
        [this, query_text, expected_count, &found]() -> Result<bool> {
          std::lock_guard lock(mutex_);
          found.clear();
          for (const auto& [_, trace] : traces_) {
            if (trace.query_text == query_text) {
              found.push_back(trace);
            }
          }
          return found.size() >= expected_count;
        },
        kOtelBatchScheduleDelayMs * kTimeMultiplier * 30ms,
        Format("$0 trace(s) for query '$1'", expected_count, query_text)));
    return found;
  }

  std::optional<Span> FindRootSpan(const std::string& trace_id) const EXCLUDES(mutex_) {
    std::lock_guard lock(mutex_);
    auto it = traces_.find(trace_id);
    if (it == traces_.end()) return std::nullopt;
    for (const auto& span : it->second.spans) {
      if (span.op_name == "query") {
        return span;
      }
    }
    return std::nullopt;
  }

  // Waits until each name in child_op_names has a span whose parent_span_id
  // matches the span_id of the first span named parent_op_name.
  Status VerifyChildSpansOf(
      std::string_view trace_id,
      std::string_view parent_op_name,
      const std::vector<std::string>& child_op_names) const EXCLUDES(mutex_) {
    return WaitFor(
        [this, trace_id, parent_op_name, &child_op_names]() -> Result<bool> {
          std::lock_guard lock(mutex_);
          auto it = traces_.find(std::string(trace_id));
          if (it == traces_.end()) return false;
          const auto& spans = it->second.spans;

          auto parent_it = std::find_if(
              spans.begin(), spans.end(),
              [parent_op_name](const Span& s) { return s.op_name == parent_op_name; });
          if (parent_it == spans.end()) return false;

          const auto& parent_id = parent_it->span_id;
          for (const auto& child_name : child_op_names) {
            auto found = std::any_of(
                spans.begin(), spans.end(),
                [&parent_id, &child_name](const Span& s) {
                  return s.op_name == child_name && s.parent_span_id == parent_id;
                });
            if (!found) return false;
          }
          return true;
        },
        kOtelBatchScheduleDelayMs * kTimeMultiplier * 30ms,
        Format("Child spans of '$0' in trace '$1'", parent_op_name, trace_id));
  }

  // Waits for a span in trace_id matching child_matches whose parent in the same trace matches
  // parent_matches. Returns the child span.
  template <class ChildMatcher, class ParentMatcher>
  Result<Span> WaitForParentedSpan(
      std::string_view trace_id, const ChildMatcher& child_matches,
      const ParentMatcher& parent_matches, const std::string& description) const EXCLUDES(mutex_) {
    Span child_span;
    RETURN_NOT_OK(WaitFor(
        [&]() -> Result<bool> {
          std::lock_guard lock(mutex_);
          auto it = traces_.find(std::string(trace_id));
          if (it == traces_.end()) return false;
          const auto& spans = it->second.spans;
          for (const auto& child : spans) {
            if (child.parent_span_id.empty() || !child_matches(child)) {
              continue;
            }
            for (const auto& parent : spans) {
              if (parent.span_id == child.parent_span_id && parent_matches(parent)) {
                child_span = child;
                return true;
              }
            }
          }
          return false;
        },
        kOtelBatchScheduleDelayMs * kTimeMultiplier * 50ms, description));
    return child_span;
  }

  // Waits for a cross-boundary pairing in trace_id: a server-kind span (service_name ==
  // server_service, op name starting with op_prefix) whose parent_span_id is the span_id of a
  // client-kind span (service_name == client_service, same op_prefix). This proves the query's
  // trace propagated from caller to callee. Returns the server span on success.
  Result<Span> WaitForRemoteChildSpan(
      std::string_view trace_id, std::string_view op_prefix,
      std::string_view client_service, std::string_view server_service) const EXCLUDES(mutex_) {
    return WaitForParentedSpan(
        trace_id,
        [&](const Span& server) {
          return server.service_name == server_service &&
                 server.kind == otlp_trace::Span::SPAN_KIND_SERVER &&
                 server.op_name.starts_with(op_prefix);
        },
        [&](const Span& client) {
          return client.service_name == client_service &&
                 client.kind == otlp_trace::Span::SPAN_KIND_CLIENT &&
                 client.op_name.starts_with(op_prefix);
        },
        Format("Remote child span '$0*' on '$1' linked to '$2' in trace '$3'",
               op_prefix, server_service, client_service, trace_id));
  }

  // Waits for three spans in trace_id, each the parent of the next, all with op names starting
  // with op_prefix:
  //
  //   inbound on service A -> outbound on service A -> inbound on downstream_service
  //
  // Returns the last one.
  Result<Span> WaitForLocalHopToRemoteSpan(
      std::string_view trace_id, std::string_view op_prefix,
      std::string_view downstream_service) const EXCLUDES(mutex_) {
    // True if span is an RPC span of the given kind whose op name starts with op_prefix.
    auto matches = [&op_prefix](const Span& span, int kind) {
      return span.op_name.starts_with(op_prefix) && span.kind == kind;
    };

    Span downstream_span;
    RETURN_NOT_OK(WaitFor(
        [&]() -> Result<bool> {
          std::lock_guard lock(mutex_);
          auto it = traces_.find(std::string(trace_id));
          if (it == traces_.end()) return false;
          const auto& spans = it->second.spans;
          for (const auto& downstream : spans) {
            if (downstream.service_name != downstream_service ||
                !matches(downstream, otlp_trace::Span::SPAN_KIND_SERVER) ||
                downstream.parent_span_id.empty()) {
              continue;
            }
            for (const auto& client : spans) {
              if (client.span_id != downstream.parent_span_id ||
                  !matches(client, otlp_trace::Span::SPAN_KIND_CLIENT) ||
                  client.parent_span_id.empty()) {
                continue;
              }
              for (const auto& server : spans) {
                if (server.span_id != client.parent_span_id ||
                    server.service_name != client.service_name ||
                    !matches(server, otlp_trace::Span::SPAN_KIND_SERVER)) {
                  continue;
                }
                downstream_span = downstream;
                return true;
              }
            }
          }
          return false;
        },
        kOtelBatchScheduleDelayMs * kTimeMultiplier * 50ms,
        Format("Chain inbound -> outbound -> '$0' inbound for '$1*' in trace '$2'",
               downstream_service, op_prefix, trace_id)));
    return downstream_span;
  }

  // Waits for a span from child_service in trace_id whose query text starts with
  // child_query_prefix and whose parent is a span from parent_service with an op name starting
  // with parent_op_prefix. Returns the child span.
  Result<Span> WaitForCrossServiceChildSpan(
      std::string_view trace_id, std::string_view parent_service,
      std::string_view parent_op_prefix, std::string_view child_service,
      std::string_view child_query_prefix) const EXCLUDES(mutex_) {
    return WaitForParentedSpan(
        trace_id,
        [&](const Span& child) {
          return child.service_name == child_service &&
                 child.query_text.starts_with(child_query_prefix);
        },
        [&](const Span& parent) {
          return parent.service_name == parent_service &&
                 parent.op_name.starts_with(parent_op_prefix);
        },
        Format("Span on '$0' for '$1*' parented by a '$2' span '$3*' in trace '$4'",
               child_service, child_query_prefix, parent_service, parent_op_prefix, trace_id));
  }

 private:
  void HandleTraceRequest(const Webserver::WebRequest& req, Webserver::WebResponse* resp) {
    if (req.request_method != "POST") {
      resp->code = 405;
      return;
    }

    otlp::ExportTraceServiceRequest request;
    if (!request.ParseFromString(req.post_data)) {
      resp->code = 400;
      return;
    }

    resp->code = RecordSpans(request) ? 503 : 200;
  }

  // Returns whether the request comes from failing_service_.
  bool RecordSpans(const otlp::ExportTraceServiceRequest& request) {
    std::lock_guard lock(mutex_);
    bool fail = false;
    for (const auto& resource_spans : request.resource_spans()) {
      const auto service_name =
          FindStringAttribute(resource_spans.resource().attributes(), "service.name");
      fail = fail || (!failing_service_.empty() && service_name == failing_service_);
      for (const auto& traces : resource_spans.scope_spans()) {
        for (const auto& span : traces.spans()) {
          const auto trace_id = b2a_hex(span.trace_id());

          // Insert if new, or get existing; handles spans arriving in multiple batches
          auto& trace = traces_[trace_id];
          if (trace.trace_id.empty()) {
            trace.trace_id = trace_id;
          }

          // Only take query_text from the first query span we see for this trace
          if (trace.query_text.empty() && span.name() == "query") {
            trace.query_text = FindStringAttribute(span.attributes(), "query.text");
          }
          Span new_span{
              .service_name = service_name,
              .op_name = span.name(),
              .query_text = FindStringAttribute(span.attributes(), "query.text"),
              .trace_id = trace_id,
              .parent_span_id = b2a_hex(span.parent_span_id()),
              .span_id = b2a_hex(span.span_id()),
              .db_id = FindIntAttribute(span.attributes(), "db.id"),
              .user_id = FindIntAttribute(span.attributes(), "user.id"),
              .status_message = span.status().message(),
              .status_code = span.status().code(),
              .str_attrs = {},
              .int_attrs = {},
              .bool_attrs = {},
              .start_nanos = span.start_time_unix_nano(),
              .end_nanos = span.end_time_unix_nano(),
              .kind = span.kind(),
          };
          for (const auto& attr : span.attributes()) {
            if (attr.value().has_string_value()) {
              new_span.str_attrs[attr.key()] = attr.value().string_value();
            } else if (attr.value().has_int_value()) {
              new_span.int_attrs[attr.key()] = attr.value().int_value();
            } else if (attr.value().has_bool_value()) {
              new_span.bool_attrs[attr.key()] = attr.value().bool_value();
            }
          }
          trace.spans.push_back(std::move(new_span));
        }
      }
    }
    return fail;
  }

  mutable std::mutex mutex_;
  // trace_id -> (query_text, spans)
  TraceMap traces_ GUARDED_BY(mutex_);
  std::string endpoint_;
  std::unique_ptr<Webserver> server_;
  std::string failing_service_ GUARDED_BY(mutex_);
};

class DistTraceTest : public LibPqTestBase {
 public:
  virtual ~DistTraceTest() = default;

  void SetUp() override {
    LibPqTestBase::SetUp();
    conn_ = ASSERT_RESULT(Connect(true /* simple_query_protocol */));
    std::tie(db_oid_, user_oid_) = ASSERT_RESULT(FetchDbAndUserOid());
  }

  void UpdateMiniClusterOptions(ExternalMiniClusterOptions* options) override {
    ASSERT_OK(collector_.Start());
    ConfigureClusterOptions(options);
    ConfigureDistTraceOptions(options);
  }

 protected:
  virtual bool UsePgClientSharedMemory() const {
    return true;
  }

  void ConfigureClusterOptions(ExternalMiniClusterOptions* options) {
    options->replication_factor = 1;
    // Force object locks over the exchange (fastpath produces no request, hence no span).
    options->extra_tserver_flags.push_back("--enable_object_lock_fastpath=false");
    options->extra_tserver_flags.push_back(
        Format("--pg_client_extra_timeout_ms=$0", kPgClientExtraTimeoutMs));
    options->extra_tserver_flags.push_back(
        Format("--pg_client_use_shared_memory=$0", UsePgClientSharedMemory()));
    if (UsePgClientSharedMemory()) {
      // Object locking defaults off in debug builds; the AcquireObjectLock exchange needs it on.
      ToggleDDLMode(options->extra_tserver_flags, /* use_legacy = */ false);
      ToggleDDLMode(options->extra_master_flags, /* use_legacy = */ false);
    }
  }

  virtual void ConfigureDistTraceOptions(ExternalMiniClusterOptions* options) {
    // Export from tservers and masters both, so spans that cross to the master reach the collector.
    for (auto* flags : {&options->extra_tserver_flags, &options->extra_master_flags}) {
      AppendFlagToAllowedPreviewFlagsCsv(*flags, "otel_collector_traces_endpoint");
      flags->push_back(Format("--otel_collector_traces_endpoint=$0", collector_.Url()));
      flags->push_back(Format("--otel_batch_schedule_delay_ms=$0", kOtelBatchScheduleDelayMs));
      flags->push_back(
          Format("--otel_batch_max_export_batch_size=$0", kOtelBatchMaxExportBatchSize));
      flags->push_back(Format("--otel_batch_max_queue_size=$0", kOtelBatchMaxQueueSize));
    }
  }

  int GetNumTabletServers() const override {
    return 1;
  }

  static std::vector<TestQuery> GetTestQueries(std::string_view table) {
    return {
        {QueryExecMode::kExecute, IsUtility::kTrue,
            Format("create table $0 (id int, val text)", table),
            {{SpanType::kRoot, 1},
             {SpanType::kParse, 2},
             {SpanType::kRewrite, 4},
             {SpanType::kPlan, 3},
             {SpanType::kExecute, 1},
             {SpanType::kCommit, 1}}},
        {QueryExecMode::kExecute, IsUtility::kFalse,
            Format("insert into $0 values (1, 'hello')", table),
            {{SpanType::kRoot, 1},
             {SpanType::kParse, 1},
             {SpanType::kRewrite, 1},
             {SpanType::kPlan, 1},
             {SpanType::kExecute, 2},
             {SpanType::kCommit, 1}}},
        {QueryExecMode::kFetch, IsUtility::kFalse,
            Format("select * from $0", table),
            {{SpanType::kRoot, 1},
             {SpanType::kParse, 1},
             {SpanType::kRewrite, 1},
             {SpanType::kPlan, 1},
             {SpanType::kExecute, 1},
             {SpanType::kCommit, 1}}},
        {QueryExecMode::kExecute, IsUtility::kFalse,
            Format("update $0 set val = 'world' where id = 1", table),
            {{SpanType::kRoot, 1},
             {SpanType::kParse, 1},
             {SpanType::kRewrite, 1},
             {SpanType::kPlan, 1},
             {SpanType::kExecute, 2},
             {SpanType::kCommit, 1}}},
        {QueryExecMode::kExecute, IsUtility::kFalse,
            Format("delete from $0 where id = 1", table),
            {{SpanType::kRoot, 1},
             {SpanType::kParse, 1},
             {SpanType::kRewrite, 1},
             {SpanType::kPlan, 1},
             {SpanType::kExecute, 2},
             {SpanType::kCommit, 1}}},
        {QueryExecMode::kExecute, IsUtility::kTrue,
            Format("alter table $0 add column extra int", table),
            {{SpanType::kRoot, 1},
             {SpanType::kParse, 2},
             {SpanType::kRewrite, 3},
             {SpanType::kPlan, 2},
             {SpanType::kExecute, 1},
             {SpanType::kCommit, 1}}},
    };
  }

  Status ExecuteQuery(const std::string& query, QueryExecMode mode) {
    if (mode == QueryExecMode::kFetch) {
      RETURN_NOT_OK(conn_->Fetch(query));
    } else {
      RETURN_NOT_OK(conn_->Execute(query));
    }
    return Status::OK();
  }

  Result<std::pair<int64_t, int64_t>> FetchDbAndUserOid() {
    // TODO (#30816): FetchRow<T> for non-string types fails on simple query protocol connections
    auto db_oid_result = VERIFY_RESULT(
        conn_->Fetch("SELECT oid FROM pg_database WHERE datname = current_database()"));
    auto db_oid = static_cast<int64_t>(std::stoul(PQgetvalue(db_oid_result.get(), 0, 0)));

    // TODO (#30816): FetchRow<T> for non-string types fails on simple query protocol connections
    auto user_oid_result =
        VERIFY_RESULT(conn_->Fetch("SELECT oid FROM pg_authid WHERE rolname = current_user"));
    auto user_oid = static_cast<int64_t>(std::stoul(PQgetvalue(user_oid_result.get(), 0, 0)));

    return std::make_pair(db_oid, user_oid);
  }

  Span GetSpan(
      std::string_view op_name, std::string_view trace_id,
      std::string_view query_text = {}, int64_t db_id = 0, int64_t user_id = 0) const {
    return Span{
        .service_name = "ysql",
        .op_name = std::string(op_name),
        .query_text = std::string(query_text),
        .trace_id = std::string(trace_id),
        .parent_span_id = {},
        .span_id = {},
        .db_id = db_id,
        .user_id = user_id,
        .status_message = {},
        .status_code = otlp_trace::Status::STATUS_CODE_UNSET,
        .str_attrs = {},
        .int_attrs = {},
        .bool_attrs = {},
    };
  }

  Trace MakeExpectedTrace(
      std::string_view query, std::string_view trace_id,
      const std::vector<ExpectedSpan>& expected_spans) const {

    Trace trace = {
        .trace_id = std::string(trace_id),
        .query_text = std::string(query),
        .spans = {},
    };

    for (const auto& [span_type, count] : expected_spans) {
      for (size_t i = 0; i < count; ++i) {
        switch (span_type) {
          case SpanType::kRoot:
            trace.spans.push_back(GetSpan("query", trace_id, query, db_oid_, user_oid_));
            break;
          case SpanType::kParse:
            trace.spans.push_back(GetSpan("parse", trace_id));
            break;
          case SpanType::kRewrite:
            trace.spans.push_back(GetSpan("rewrite", trace_id));
            break;
          case SpanType::kExecute:
            trace.spans.push_back(GetSpan("execute", trace_id));
            break;
          case SpanType::kPlan:
            trace.spans.push_back(GetSpan("plan", trace_id));
            break;
          case SpanType::kCommit:
            trace.spans.push_back(GetSpan("commit", trace_id));
            break;
          case SpanType::kAbort:
            trace.spans.push_back(GetSpan("abort", trace_id));
            break;
          case SpanType::kExtParse:
            trace.spans.push_back(GetSpan("ext.parse", trace_id));
            break;
          case SpanType::kExtBind:
            trace.spans.push_back(GetSpan("ext.bind", trace_id));
            break;
          case SpanType::kExtExecute:
            trace.spans.push_back(GetSpan("ext.execute", trace_id));
            break;
          case SpanType::kExtSync:
            trace.spans.push_back(GetSpan("ext.sync", trace_id));
            break;
          case SpanType::kExtDescribe:
            trace.spans.push_back(GetSpan("ext.describe", trace_id));
            break;
          case SpanType::kExtFlush:
            trace.spans.push_back(GetSpan("ext.flush", trace_id));
            break;
        }
      }
    }

    std::sort(trace.spans.begin(), trace.spans.end());
    return trace;
  }

  Status SetSampleRate(const std::string& rate) {
    RETURN_NOT_OK(cluster_->SetFlagOnTServers("ysql_yb_dist_trace_sample_rate", rate));
    return WaitFor(
        [this, &rate]() -> Result<bool> {
          return VERIFY_RESULT(conn_->FetchRow<std::string>(
              "SHOW yb_dist_trace_sample_rate")) == rate;
        },
        30s * kTimeMultiplier, Format("yb_dist_trace_sample_rate = $0", rate));
  }

  Status CreateTable(const std::string& table_name, int num_rows = 20) {
    RETURN_NOT_OK(conn_->ExecuteFormat("CREATE TABLE $0 (id int, val text)", table_name));
    RETURN_NOT_OK(conn_->ExecuteFormat(
        "INSERT INTO $0 SELECT g, 'row_' || g FROM generate_series(1,$1) g",
        table_name, num_rows));
    return Status::OK();
  }

  Status VerifyExecNodeSpan(
      const std::string& trigger_query, const std::string& expected_span_name) {
    auto tp = GenerateTraceparent();
    RETURN_NOT_OK(conn_->ExecuteFormat(
        "SET yb_dist_tracecontext = 'traceparent=''$0'''", tp.full));

    RETURN_NOT_OK(conn_->Fetch(trigger_query));

    RETURN_NOT_OK(WaitFor(
        [&]() -> Result<bool> {
          return collector_.HasSpanWithName(tp.trace_id, expected_span_name);
        },
        kOtelBatchScheduleDelayMs * kTimeMultiplier * 30ms,
        Format("Waiting for $0 span for: $1", expected_span_name, trigger_query)));

    RETURN_NOT_OK(conn_->Execute("RESET yb_dist_tracecontext"));
    return Status::OK();
  }

  Status VerifySpiSpanCount(const std::string& trace_id, size_t expected_count) {
    return collector_.VerifySpanCountInTrace(trace_id, "spi.query", expected_count);
  }

  // Verifies that get_cached_plan and execute are child spans of spi.query.
  // Note: parse is emitted before spi.query starts (at function compile time),
  // so it is a sibling of spi.query, not a child.
  Status VerifySpiQueryChildSpans(const std::string& trace_id) {
    return collector_.VerifyChildSpansOf(
        trace_id, "spi.query", {"get_cached_plan", "execute"});
  }

  Result<Span> WaitForSpanWithTableName(
      const std::string& trace_id, std::string_view span_name_prefix,
      std::string_view table_name) const {
    return WaitForSpanWithAttr(
        trace_id, span_name_prefix, "rpc.table_names",
        [table_name](const std::string& names) {
          return names.find(table_name) != std::string::npos;
        });
  }

  // Waits for a span whose name starts with span_name_prefix and whose string attribute `key`
  // satisfies `match`.
  Result<Span> WaitForSpanWithAttr(
      const std::string& trace_id, std::string_view span_name_prefix, const std::string& key,
      const std::function<bool(const std::string&)>& match) const {
    std::optional<Span> span;
    RETURN_NOT_OK(WaitFor(
        [&]() -> Result<bool> {
          span = collector_.FindSpanWithNamePrefixAndAttr(trace_id, span_name_prefix, key, match);
          return span.has_value();
        },
        kOtelBatchScheduleDelayMs * kTimeMultiplier * 50ms,
        Format("$0 span with attribute $1 to appear", span_name_prefix, key)));
    return *span;
  }

  Result<Span> WaitForSpanWithAttr(
      const std::string& trace_id, std::string_view span_name_prefix, const std::string& key,
      const std::string& value) const {
    return WaitForSpanWithAttr(
        trace_id, span_name_prefix, key,
        [&value](const std::string& actual) { return actual == value; });
  }

  Result<std::string> FetchTableOid(const std::string& table_name) {
    // TODO (#30816): FetchRow<T> for non-string types fails on simple query protocol connections
    return conn_->FetchRow<std::string>(
        Format("SELECT oid::text FROM pg_class WHERE relname = '$0'", table_name));
  }

  // The YB table id, as Perform requests carry it.
  Result<std::string> FetchYbTableId(const std::string& table_name) {
    auto table_oid = VERIFY_RESULT(FetchTableOid(table_name));
    return GetPgsqlTableId(
        static_cast<uint32_t>(db_oid_), static_cast<uint32_t>(std::stoul(table_oid)));
  }

  Result<std::vector<std::string>> FetchTabletIds(const std::string& table_name) {
    return conn_->FetchRows<std::string>(
        Format("SELECT tablet_id FROM yb_local_tablets WHERE table_name = '$0'", table_name));
  }

  std::vector<std::string>& CaptureWarnings() {
    warnings_.clear();
    conn_->SetNoticeProcessor(
        [](void* arg, const char* message) {
          static_cast<std::vector<std::string>*>(arg)->emplace_back(message);
        },
        &warnings_);
    return warnings_;
  }

  static constexpr auto kTraceparentValueTooShort = "11111111";
  static constexpr auto kTraceparentValueTooLong =
      "111111111111111111111111111111111111111111111111111111111111";

  inline static const std::vector<std::string> kInvalidTraceparentValues = {
      "00-00000000000000000000000000000000-0000000000000005-01", // All zeros trace ID
      "00-00000000000000000000000000000009-0000000000000000-01", // All zeros parent ID
      "00-ZZZZZZZZZZZZZZZZZZZZZZZZZZZZZZZZ-0000000000000005-01", // Invalid hex for trace ID
      "00-00000000000000000000000000000009-ZZZZZZZZZZZZZZZZ-01", // Invalid hex for parent ID
  };

  std::optional<pgwrapper::PGConn> conn_;
  OtlpHttpCollector collector_;
  int64_t db_oid_ = 0;
  int64_t user_oid_ = 0;
  std::vector<std::string> warnings_;
};

class DistTraceDisabledTest : public DistTraceTest {
 public:
  void UpdateMiniClusterOptions(ExternalMiniClusterOptions* options) override {
    ConfigureClusterOptions(options);
  }

  void ConfigureClusterOptions(ExternalMiniClusterOptions* options) {
    options->replication_factor = 1;
  }

  int GetNumTabletServers() const override {
    return 1;
  }
};

class DistTraceRpcTest : public DistTraceTest {
 protected:
  bool UsePgClientSharedMemory() const override {
    return false;
  }

  void ConfigureDistTraceOptions(ExternalMiniClusterOptions* options) override {
    DistTraceTest::ConfigureDistTraceOptions(options);
    options->extra_tserver_flags.push_back("--ysql_beta_feature_tablegroup=true");
  }
};

class DistTraceRpcTimeoutTest : public DistTraceRpcTest {
 protected:
  void ConfigureDistTraceOptions(ExternalMiniClusterOptions* options) override {
    DistTraceRpcTest::ConfigureDistTraceOptions(options);
    options->extra_tserver_flags.push_back("--ysql_client_read_write_timeout_ms=100");
    options->extra_tserver_flags.push_back("--pg_client_extra_timeout_ms=0");
  }
};

class DistTraceTxnHeartbeatTest : public DistTraceTest {
 protected:
  void ConfigureDistTraceOptions(ExternalMiniClusterOptions* options) override {
    DistTraceTest::ConfigureDistTraceOptions(options);
    // 50ms heartbeats: a leaked heartbeat sequence emits ~20 UpdateTransaction spans over the
    // test's 1s window.
    options->extra_tserver_flags.push_back("--transaction_heartbeat_usec=50000");
    // Keep ROLLBACK from sending UpdateTransaction(IMMEDIATE_CLEANUP) to participants, so
    // heartbeats are the only UpdateTransaction the transaction could produce.
    options->extra_tserver_flags.push_back("--TEST_disable_proactive_txn_cleanup_on_abort=true");
  }
};

// Counts the lines matching a pattern in the output of one daemon, including its postgres logs.
class DaemonLogCounter : public ExternalDaemon::StringListener {
 public:
  DaemonLogCounter(ExternalDaemon* daemon, std::string pattern)
      : daemon_(daemon), pattern_(std::move(pattern)) {
    daemon_->SetLogListener(this);
  }

  ~DaemonLogCounter() {
    daemon_->RemoveLogListener(this);
  }

  void Handle(const GStringPiece& s) override {
    if (s.find(pattern_) != GStringPiece::npos) {
      ++count_;
    }
  }

  int Count() const { return count_; }

  Status WaitForCount(int count) {
    return WaitFor(
        [this, count] { return count_ >= count; }, 30s * kTimeMultiplier,
        Format("$0 lines with '$1'", count, pattern_));
  }

 private:
  ExternalDaemon* const daemon_;
  const std::string pattern_;
  std::atomic<int> count_{0};
};

// Runs traced statements against a collector that cannot take one process's spans, and checks that
// a runtime change of ysql_yb_otel_log_throttle_interval_secs reaches that process.
class DistTraceOtelLogThrottleTest : public DistTraceTest {
 protected:
  void ConfigureDistTraceOptions(ExternalMiniClusterOptions* options) override {
    auto endpoint = ASSERT_RESULT(StartCollector());
    for (auto* flags : {&options->extra_tserver_flags, &options->extra_master_flags}) {
      AppendFlagToAllowedPreviewFlagsCsv(*flags, "otel_collector_traces_endpoint");
      flags->push_back(Format("--otel_collector_traces_endpoint=$0", endpoint));
      flags->push_back("--otel_batch_max_export_batch_size=1");
      flags->push_back("--ysql_yb_otel_log_throttle_interval_secs=3600");
    }
  }

  // Returns the collector URL.
  virtual Result<std::string> StartCollector() = 0;

  // Returns once the collector has seen every span or the statements have returned. The last
  // throttled message can still be in flight, so do not build an exact count on it.
  virtual Status WaitForSpansProcessed(const std::vector<std::string>& trace_ids) = 0;

  // Returns how many throttled messages the process under test has produced so far, logged or
  // suppressed. No other process in LoggingDaemon() produces them, so its matching lines are the
  // throttler's output alone.
  virtual size_t Messages() = 0;

  virtual ExternalDaemon* LoggingDaemon() { return cluster_->tablet_server(0); }

  virtual Status RunTracedStatement(PGConn* conn, const TraceparentInfo& traceparent) {
    return ResultToStatus(conn->FetchFormat("/*traceparent='$0'*/ SELECT 1", traceparent.full));
  }

  // Postgres backends get the new value through the GUC, after yb-tserver rewrites the PG conf.
  virtual Status SetInterval(PGConn* conn, const std::string& secs) {
    RETURN_NOT_OK(cluster_->SetFlagOnTServers("ysql_yb_otel_log_throttle_interval_secs", secs));
    return WaitFor(
        [conn, &secs]() -> Result<bool> {
          return VERIFY_RESULT(conn->FetchRow<std::string>(
              "SHOW yb_otel_log_throttle_interval_secs")) == secs;
        },
        30s * kTimeMultiplier, Format("yb_otel_log_throttle_interval_secs = $0", secs));
  }

  Status RunTracedStatements(PGConn* conn) {
    std::vector<std::string> trace_ids;
    for (int i = 0; i < kStatements; ++i) {
      auto traceparent = GenerateTraceparent();
      RETURN_NOT_OK(RunTracedStatement(conn, traceparent));
      trace_ids.push_back(std::move(traceparent.trace_id));
    }
    ++batches_;
    return WaitForSpansProcessed(trace_ids);
  }

  // Each phase reads the line count before the message count. A message counted after that read
  // is logged after it too, so the expected count is a lower bound on the lines that follow.
  void TestIntervalChange(const std::string& pattern) {
    DaemonLogCounter counter(LoggingDaemon(), pattern);

    // The process logs the first message of its 3600s window and suppresses the rest.
    auto conn1 = ASSERT_RESULT(Connect());
    ASSERT_OK(RunTracedStatements(&conn1));
    ASSERT_OK(counter.WaitForCount(1));
    ASSERT_EQ(counter.Count(), 1);

    ASSERT_OK(SetInterval(&conn1, "0"));
    ASSERT_NO_FATALS(RunAndExpectEveryMessageLogged(&counter, &conn1));

    // A new backend's spawn env still holds 3600, so this checks that it reads the GUC.
    auto conn2 = ASSERT_RESULT(Connect());
    ASSERT_NO_FATALS(RunAndExpectEveryMessageLogged(&counter, &conn2));
  }

  void RunAndExpectEveryMessageLogged(DaemonLogCounter* counter, PGConn* conn) {
    auto lines_before = counter->Count();
    auto messages_before = Messages();
    ASSERT_OK(RunTracedStatements(conn));
    // A throttled process logs at most one line, which cannot cover kStatements messages.
    ASSERT_OK(counter->WaitForCount(
        narrow_cast<int>(lines_before + Messages() - messages_before)));
  }

  size_t batches_ = 0;
  static constexpr int kStatements = 10;
};

// Accepts connections and never replies. The backend export thread blocks on its first span, so
// with a one-span queue the backend drops every later span. yb-tserver keeps the default
// otel_batch_max_queue_size, which these queries cannot fill, so every drop is the backend's.
class DistTraceStalledCollectorTest : public DistTraceOtelLogThrottleTest {
 protected:
  void ConfigureDistTraceOptions(ExternalMiniClusterOptions* options) override {
    DistTraceOtelLogThrottleTest::ConfigureDistTraceOptions(options);
    options->extra_tserver_flags.push_back("--otel_ysql_batch_max_queue_size=1");
  }

  Result<std::string> StartCollector() override {
    RETURN_NOT_OK(stalled_collector_.Init(0));
    RETURN_NOT_OK(stalled_collector_.BindAndListen(
        VERIFY_RESULT(ParseEndpoint("127.0.0.1:0", 0)), 128 /* listen_queue_size */));
    Endpoint endpoint;
    RETURN_NOT_OK(stalled_collector_.GetSocketAddress(&endpoint));
    return Format("http://$0/v1/traces", endpoint);
  }

  // The backend drops a span inside the call that ends it, so the query has dropped its spans by
  // the time it returns.
  Status WaitForSpansProcessed(const std::vector<std::string>&) override {
    return Status::OK();
  }

  // Each query drops at least one span.
  size_t Messages() override { return batches_ * kStatements; }

  void DoBeforeTearDown() override {
    // Blocked exports would hold up daemon shutdown until they time out. Closing the listener
    // resets the connections it never accepted.
    WARN_NOT_OK(stalled_collector_.Close(), "Failed to close the stalled collector");
    DistTraceOtelLogThrottleTest::DoBeforeTearDown();
  }

 private:
  Socket stalled_collector_;
};

// Records every span and fails only the postgres backends' exports. yb-tserver exports the same
// traces without failures, so every failure line in its output is a backend's. The exporter
// retries only when built with WITH_OTLP_RETRY_PREVIEW, which thirdparty leaves off.
class DistTraceFailingCollectorTest : public DistTraceOtelLogThrottleTest {
 protected:
  Result<std::string> StartCollector() override {
    collector_.FailExportsFrom(std::string(FailingService()));
    return collector_.Url();
  }

  virtual std::string_view FailingService() const { return "ysql"; }

  // The root span ends last, and the export thread sends one span per batch in order.
  Status WaitForSpansProcessed(const std::vector<std::string>& trace_ids) override {
    return WaitFor(
        [this, &trace_ids] {
          return std::all_of(trace_ids.begin(), trace_ids.end(), [this](const auto& trace_id) {
            return collector_.HasSpanWithName(trace_id, "query");
          });
        },
        30s * kTimeMultiplier, "Root spans of all queries at the collector");
  }

  // With one span per batch, each span is one failed export.
  size_t Messages() override { return collector_.CountSpansFromService(FailingService()); }
};

// Fails only yb-master's exports. Traced DDLs reach yb-master, which reads the runtime flag
// directly.
class DistTraceFailingMasterCollectorTest : public DistTraceFailingCollectorTest {
 protected:
  std::string_view FailingService() const override { return "Master"; }

  ExternalDaemon* LoggingDaemon() override { return cluster_->master(); }

  Status RunTracedStatement(PGConn* conn, const TraceparentInfo& traceparent) override {
    RETURN_NOT_OK(conn->ExecuteFormat(
        "SET yb_dist_tracecontext = 'traceparent=''$0'''", traceparent.full));
    return conn->ExecuteFormat("CREATE TABLE throttle_$0 (k int PRIMARY KEY)", next_table_++);
  }

  Status WaitForSpansProcessed(const std::vector<std::string>& trace_ids) override {
    return WaitFor(
        [this, &trace_ids] {
          return std::all_of(trace_ids.begin(), trace_ids.end(), [this](const auto& trace_id) {
            return collector_.HasSpanFromService(trace_id, FailingService());
          });
        },
        30s * kTimeMultiplier, "yb-master spans of all DDLs at the collector");
  }

  Status SetInterval(PGConn*, const std::string& secs) override {
    return cluster_->SetFlagOnMasters("ysql_yb_otel_log_throttle_interval_secs", secs);
  }

 private:
  int next_table_ = 0;
};

class DistTraceConnMgrTest : public LibPqTestBase {
 protected:
  void UpdateMiniClusterOptions(ExternalMiniClusterOptions* options) override {
    options->replication_factor = 1;
    options->enable_ysql_conn_mgr = true;
    // Any non-empty endpoint enables tracing, which yb_dist_tracecontext requires; no
    // collector needs to listen.
    AppendFlagToAllowedPreviewFlagsCsv(
        options->extra_tserver_flags, "otel_collector_traces_endpoint");
    options->extra_tserver_flags.push_back(
        "--otel_collector_traces_endpoint=http://127.0.0.1:1");
  }

  int GetNumTabletServers() const override {
    return 1;
  }
};

}  // namespace

TEST_F(DistTraceTest, TestTraceparentComment) {
  std::vector<Trace> expected_query_traces;

  ASSERT_OK(conn_->Execute("SET yb_enable_spi_dist_tracing = false"));

  for (const auto& [mode, is_utility, query, expected_spans] : GetTestQueries("test_comment")) {
    auto tp = GenerateTraceparent();
    auto traced_query = Format("/*traceparent='$0'*/ $1;", tp.full, query);
    ASSERT_OK(ExecuteQuery(traced_query, mode));
    expected_query_traces.push_back(
        MakeExpectedTrace(traced_query, tp.trace_id, expected_spans));
  }

  ASSERT_OK(collector_.VerifyAgainstCollectorTraces(expected_query_traces));
}

TEST_F(DistTraceTest, TestTraceparentGuc) {
  ASSERT_OK(conn_->Execute("SET yb_enable_spi_dist_tracing = false"));

  for (const auto& [mode, is_utility, query, expected_spans] : GetTestQueries("test_guc")) {
    auto tp = GenerateTraceparent();
    ASSERT_OK(conn_->ExecuteFormat("SET yb_dist_tracecontext = 'traceparent=''$0'''", tp.full));
    ASSERT_OK(ExecuteQuery(query, mode));

    // Verify immediately, before the next iteration's SET adds its own spans to this trace.
    ASSERT_OK(collector_.VerifyAgainstCollectorTraces(
        {MakeExpectedTrace(query, tp.trace_id, expected_spans)}));
  }
}

TEST_F(DistTraceTest, TestGucPriorityOverComment) {
  const auto& warnings = CaptureWarnings();

  auto guc_tp = GenerateTraceparent();
  auto comment_tp = GenerateTraceparent();

  ASSERT_OK(conn_->ExecuteFormat(
      "SET yb_dist_tracecontext = 'traceparent=''$0'''", guc_tp.full));

  auto query = Format("/*traceparent='$0'*/ SELECT 1;", comment_tp.full);
  ASSERT_OK(conn_->Fetch(query));

  ASSERT_OK(collector_.VerifyAgainstCollectorTraces({
      MakeExpectedTrace(query, guc_tp.trace_id,
          {{SpanType::kRoot, 1},
           {SpanType::kParse, 1},
           {SpanType::kRewrite, 1},
           {SpanType::kPlan, 1},
           {SpanType::kExecute, 1},
           {SpanType::kCommit, 1}})}));

  ASSERT_EQ(warnings.size(), 1);
  ASSERT_STR_CONTAINS(warnings.back(),
      "yb_dist_tracecontext GUC takes priority");

  // The comment is parsed before the GUC is considered, so a malformed one reports its own
  // error instead of the priority warning.
  ASSERT_OK(conn_->FetchFormat(
      "/*traceparent='$0'*/ SELECT 1;", kInvalidTraceparentValues[0]));
  ASSERT_EQ(warnings.size(), 2);
  ASSERT_STR_CONTAINS(warnings.back(), "traceparent format is invalid");
}

TEST_F(DistTraceTest, TestTraceparentGucSetLocal) {
  Trace expected_query_trace;

  ASSERT_OK(conn_->Execute("BEGIN"));

  auto tp = GenerateTraceparent();
  ASSERT_OK(conn_->ExecuteFormat("SET LOCAL yb_dist_tracecontext = 'traceparent=''$0'''", tp.full));

  ASSERT_OK(conn_->Fetch("SELECT 1"));
  expected_query_trace = MakeExpectedTrace("SELECT 1", tp.trace_id,
      {{SpanType::kRoot, 1},
       {SpanType::kParse, 1},
       {SpanType::kRewrite, 1},
       {SpanType::kPlan, 1},
       {SpanType::kExecute, 1}});
  ASSERT_OK(collector_.VerifyAgainstCollectorTraces({expected_query_trace}));

  tp = GenerateTraceparent();
  ASSERT_OK(conn_->ExecuteFormat("SET LOCAL yb_dist_tracecontext = 'traceparent=''$0'''", tp.full));

  ASSERT_OK(conn_->Execute("COMMIT"));
  expected_query_trace = MakeExpectedTrace("COMMIT", tp.trace_id,
      {{SpanType::kRoot, 1},
       {SpanType::kParse, 1},
       {SpanType::kRewrite, 1},
       {SpanType::kExecute, 1},
       {SpanType::kCommit, 1}});

  ASSERT_OK(collector_.VerifyAgainstCollectorTraces({expected_query_trace}));

  // After COMMIT, SET LOCAL is reverted so the traceparent should be cleared.
  ASSERT_OK(conn_->Fetch("SELECT 2"));
  ASSERT_OK(collector_.VerifyQueryNotTraced("SELECT 2"));
}

TEST_F(DistTraceTest, TestMalformedTraceparentGuc) {
  ASSERT_NOK_STR_CONTAINS(conn_->Execute("SET yb_dist_tracecontext = 'random_garbage'"),
      "no traceparent field found");

  auto tp = GenerateTraceparent();
  ASSERT_NOK_STR_CONTAINS(
      conn_->ExecuteFormat("SET yb_dist_tracecontext = 'traceparent=$0''X'", tp.full),
          "traceparent value missing opening quote");

  ASSERT_NOK_STR_CONTAINS(
      conn_->ExecuteFormat("SET yb_dist_tracecontext = 'traceparent=''$0X'", tp.full),
          "traceparent value missing closing quote");

  for (const auto& tp_value : kInvalidTraceparentValues) {
    ASSERT_NOK_STR_CONTAINS(
        conn_->ExecuteFormat("SET yb_dist_tracecontext = 'traceparent=''$0'''", tp_value),
            "traceparent format is invalid");
  }

  for (const auto& tp_value : {kTraceparentValueTooShort, kTraceparentValueTooLong}) {
    ASSERT_NOK_STR_CONTAINS(
        conn_->ExecuteFormat("SET yb_dist_tracecontext = 'traceparent=''$0'''", tp_value),
        "traceparent field doesn't have the correct size");
  }

  // No spans should be recorded for the malformed traceparent values.
  ASSERT_OK(collector_.VerifyNoTracesEmitted());
}

TEST_F(DistTraceTest, TestMalformedTraceparentComment) {
  // Queries with malformed traceparent comments should succeed but produce no spans.
  // Comments that fail extraction emit a WARNING (not an error) to the client.
  const auto& warnings = CaptureWarnings();
  int num_warnings = 0;

  ASSERT_OK(conn_->Fetch(
      "/*a_regular_comment_without_any_trace_context_data_present_in_here*/ SELECT 1;"));

  auto tp = GenerateTraceparent();
  ASSERT_OK(conn_->FetchFormat("/*traceparent=$0'XX*/ SELECT 1;", tp.full));
  ASSERT_EQ(warnings.size(), ++num_warnings);
  ASSERT_STR_CONTAINS(warnings.back(), "traceparent value missing opening quote");

  ASSERT_OK(conn_->FetchFormat("/*traceparent='$0XX*/ SELECT 1;", tp.full));
  ASSERT_EQ(warnings.size(), ++num_warnings);
  ASSERT_STR_CONTAINS(warnings.back(), "traceparent value missing closing quote");

  for (const auto& tp_value : kInvalidTraceparentValues) {
    ASSERT_OK(conn_->FetchFormat("/*traceparent='$0'*/ SELECT 1;", tp_value));
    ASSERT_EQ(warnings.size(), ++num_warnings);
    ASSERT_STR_CONTAINS(warnings.back(), "traceparent format is invalid");
  }

  for (const auto& tp_value : {kTraceparentValueTooShort, kTraceparentValueTooLong}) {
    ASSERT_OK(conn_->FetchFormat("/*traceparent='$0'*/ SELECT 1;", tp_value));
    ASSERT_EQ(warnings.size(), ++num_warnings);
    ASSERT_STR_CONTAINS(warnings.back(), "traceparent field doesn't have the correct size");
  }

  // Invalid leading traceparent takes priority over a valid trailing one.
  // The leading comment is parsed first, fails validation, emits a warning,
  // and the query runs without tracing; the trailing valid traceparent is ignored.
  {
    auto tp_valid = GenerateTraceparent();
    ASSERT_OK(conn_->FetchFormat(
        "/*traceparent='$0'*/ SELECT 1 /*traceparent='$1'*/",
        kTraceparentValueTooShort, tp_valid.full));
    ASSERT_EQ(warnings.size(), ++num_warnings);
    ASSERT_STR_CONTAINS(warnings.back(), "traceparent field doesn't have the correct size");
  }

  ASSERT_OK(collector_.VerifyNoTracesEmitted());
}

TEST_F(DistTraceTest, TestValidEdgeCasesComment) {
  // Leading whitespace before the comment.
  {
    auto tp = GenerateTraceparent();
    auto query = Format("   /*traceparent='$0'*/ SELECT 1;", tp.full);
    ASSERT_OK(conn_->Fetch(query));
    ASSERT_OK(collector_.VerifyAgainstCollectorTraces({
      MakeExpectedTrace(query, tp.trace_id,
        {{SpanType::kRoot, 1},
         {SpanType::kParse, 1},
         {SpanType::kRewrite, 1},
         {SpanType::kExecute, 1},
         {SpanType::kPlan, 1},
         {SpanType::kCommit, 1}})}));
  }

  // Extra content in the comment before and after traceparent.
  {
    auto tp = GenerateTraceparent();
    auto query = Format(
        "/*some_extra_stuff traceparent='$0' more_stuff_here*/ SELECT 2;", tp.full);
    ASSERT_OK(conn_->Fetch(query));
    ASSERT_OK(collector_.VerifyAgainstCollectorTraces({
      MakeExpectedTrace(query, tp.trace_id,
        {{SpanType::kRoot, 1},
         {SpanType::kParse, 1},
         {SpanType::kRewrite, 1},
         {SpanType::kExecute, 1},
         {SpanType::kPlan, 1},
         {SpanType::kCommit, 1}})}));
  }

  // Tab and newline whitespace before the comment.
  {
    auto tp = GenerateTraceparent();
    auto query = Format("\t\n /*traceparent='$0'*/ SELECT 3;", tp.full);
    ASSERT_OK(conn_->Fetch(query));
    ASSERT_OK(collector_.VerifyAgainstCollectorTraces({
      MakeExpectedTrace(query, tp.trace_id,
        {{SpanType::kRoot, 1},
         {SpanType::kParse, 1},
         {SpanType::kRewrite, 1},
         {SpanType::kExecute, 1},
         {SpanType::kPlan, 1},
         {SpanType::kCommit, 1}})}));
  }
}

TEST_F(DistTraceTest, TestValidEdgeCasesGuc) {
  // Whitespace before traceparent= (strstr still finds the key).
  {
    auto tp = GenerateTraceparent();
    ASSERT_OK(conn_->ExecuteFormat(
        "SET yb_dist_tracecontext = '   traceparent=''$0'''", tp.full));

    auto query = "SELECT 1;";
    ASSERT_OK(conn_->Fetch(query));
    ASSERT_OK(collector_.VerifyAgainstCollectorTraces(
        {MakeExpectedTrace(query, tp.trace_id,
            {{SpanType::kRoot, 1},
             {SpanType::kParse, 1},
             {SpanType::kRewrite, 1},
             {SpanType::kPlan, 1},
             {SpanType::kExecute, 1},
             {SpanType::kCommit, 1}})}));
  }

  // Extra content before and after traceparent= (strstr still finds the key).
  {
    auto tp = GenerateTraceparent();
    ASSERT_OK(conn_->ExecuteFormat(
        "SET yb_dist_tracecontext = 'extra_before traceparent=''$0'' extra_after'", tp.full));

    auto query = "SELECT 2;";
    ASSERT_OK(conn_->Fetch(query));
    ASSERT_OK(collector_.VerifyAgainstCollectorTraces(
        {MakeExpectedTrace(query, tp.trace_id,
            {{SpanType::kRoot, 1},
             {SpanType::kParse, 1},
             {SpanType::kRewrite, 1},
             {SpanType::kPlan, 1},
             {SpanType::kExecute, 1},
             {SpanType::kCommit, 1}})}));
  }
}

TEST_F(DistTraceTest, TestTraceparentGucSetPersistsAcrossCommit) {
  Trace expected_query_trace;

  auto tp_before_txn = GenerateTraceparent();
  ASSERT_OK(
      conn_->ExecuteFormat("SET yb_dist_tracecontext = 'traceparent=''$0'''", tp_before_txn.full));

  ASSERT_OK(conn_->Execute("BEGIN"));

  auto tp1 = GenerateTraceparent();
  ASSERT_OK(conn_->ExecuteFormat("SET yb_dist_tracecontext = 'traceparent=''$0'''", tp1.full));

  ASSERT_OK(conn_->Fetch("SELECT 1"));
  expected_query_trace = MakeExpectedTrace("SELECT 1", tp1.trace_id,
    {{SpanType::kRoot, 1},
     {SpanType::kParse, 1},
     {SpanType::kRewrite, 1},
     {SpanType::kPlan, 1},
     {SpanType::kExecute, 1}});
  ASSERT_OK(collector_.VerifyAgainstCollectorTraces({expected_query_trace}));

  auto tp2 = GenerateTraceparent();
  ASSERT_OK(conn_->ExecuteFormat("SET yb_dist_tracecontext = 'traceparent=''$0'''", tp2.full));

  ASSERT_OK(conn_->Execute("COMMIT"));
  expected_query_trace = MakeExpectedTrace("COMMIT", tp2.trace_id,
    {{SpanType::kRoot, 1},
     {SpanType::kParse, 1},
     {SpanType::kRewrite, 1},
     {SpanType::kExecute, 1},
     {SpanType::kCommit, 1}});
  ASSERT_OK(collector_.VerifyAgainstCollectorTraces({expected_query_trace}));

  // After COMMIT, the last plain SET (tp2) persists, so SELECT 2 is traced
  // under tp2. Its spans accumulate in tp2's trace alongside COMMIT's spans.
  // Since both commands share a trace, we merge their individually-built
  // expected spans and re-sort before verification.
  ASSERT_OK(conn_->Fetch("SELECT 2"));
  {
    auto select2_trace = MakeExpectedTrace("SELECT 2", tp2.trace_id,
      {{SpanType::kRoot, 1},
       {SpanType::kParse, 1},
       {SpanType::kRewrite, 1},
       {SpanType::kPlan, 1},
       {SpanType::kExecute, 1},
       {SpanType::kCommit, 1}});
    expected_query_trace.spans.insert(expected_query_trace.spans.end(),
        select2_trace.spans.begin(), select2_trace.spans.end());
    std::sort(expected_query_trace.spans.begin(), expected_query_trace.spans.end());
  }
  ASSERT_OK(collector_.VerifyAgainstCollectorTraces({expected_query_trace}));

  // After RESET, traceparent is cleared and queries should not be traced.
  ASSERT_OK(conn_->Execute("RESET yb_dist_tracecontext"));

  ASSERT_OK(conn_->Fetch("SELECT 3"));
  ASSERT_OK(collector_.VerifyQueryNotTraced("SELECT 3"));
}

TEST_F(DistTraceTest, TestFailedGucSetKeepsPreviousValue) {
  auto tp = GenerateTraceparent();
  ASSERT_OK(conn_->ExecuteFormat("SET yb_dist_tracecontext = 'traceparent=''$0'''", tp.full));

  // Malformed SETs, all should fail, leaving the valid GUC intact.
  ASSERT_NOK(conn_->Execute("SET yb_dist_tracecontext = 'random_garbage'"));
  ASSERT_NOK(conn_->Execute("SET yb_dist_tracecontext = 'traceparent=''too-short'''"));
  for (const auto& tp_value : kInvalidTraceparentValues) {
    ASSERT_NOK(conn_->ExecuteFormat("SET yb_dist_tracecontext = 'traceparent=''$0'''", tp_value));
  }

  // The failed SET commands above ran under tp and polluted its trace with extra
  // spans. Set a fresh trace_id to verify SELECT 1 on a clean trace. This also
  // proves the GUC mechanism still works after the failed SETs.
  auto tp2 = GenerateTraceparent();
  ASSERT_OK(conn_->ExecuteFormat("SET yb_dist_tracecontext = 'traceparent=''$0'''", tp2.full));

  auto query = "SELECT 1;";
  ASSERT_OK(conn_->Fetch(query));
  ASSERT_OK(collector_.VerifyAgainstCollectorTraces({
      MakeExpectedTrace(query, tp2.trace_id,
          {{SpanType::kRoot, 1},
           {SpanType::kParse, 1},
           {SpanType::kRewrite, 1},
           {SpanType::kExecute, 1},
           {SpanType::kPlan, 1},
           {SpanType::kCommit, 1}}),
  }));
}

TEST_F(DistTraceTest, TestAbortSpan) {
  auto tp = GenerateTraceparent();
  ASSERT_OK(conn_->ExecuteFormat("SET yb_dist_tracecontext = 'traceparent=''$0'''", tp.full));

  ASSERT_OK(conn_->Execute("BEGIN"));
  ASSERT_NOK(conn_->Execute("SELECT * FROM nonexistent_table"));
  ASSERT_OK(conn_->Execute("ROLLBACK"));

  // All queries (BEGIN, failed SELECT, ROLLBACK) share the same trace_id.
  // Verify the trace exists and contains an abort span from the error recovery.
  ASSERT_OK(collector_.VerifyTraceContainsOpName(tp.trace_id, "abort"));
}

TEST_F(DistTraceTest, TestTraceparentCommentAppended) {
  std::vector<Trace> expected_traces;
  std::vector<std::string> untraced_queries;

  const std::vector<ExpectedSpan> kSelectSpans = {
    {SpanType::kRoot, 1}, {SpanType::kParse, 1}, {SpanType::kRewrite, 1},
    {SpanType::kExecute, 1}, {SpanType::kPlan, 1}, {SpanType::kCommit, 1},
  };

  // Trailing comment (after the query body).
  {
    auto tp = GenerateTraceparent();
    auto query = Format("SELECT 1 /*traceparent='$0'*/", tp.full);
    ASSERT_OK(conn_->Fetch(query));
    expected_traces.push_back(MakeExpectedTrace(query, tp.trace_id, kSelectSpans));
  }

  // Trailing comment with surrounding whitespace.
  {
    auto tp = GenerateTraceparent();
    auto query = Format("SELECT 2 /*traceparent='$0'*/  ", tp.full);
    ASSERT_OK(conn_->Fetch(query));
    expected_traces.push_back(MakeExpectedTrace(query, tp.trace_id, kSelectSpans));
  }

  // Leading traceparent comment wins over trailing one.
  {
    auto tp1 = GenerateTraceparent();
    auto tp2 = GenerateTraceparent();
    auto query = Format(
        "/*traceparent='$0'*/ SELECT 3 /*traceparent='$1'*/", tp1.full, tp2.full);
    ASSERT_OK(conn_->Fetch(query));
    expected_traces.push_back(MakeExpectedTrace(query, tp1.trace_id, kSelectSpans));
  }

  // Mid-query comment must NOT produce a span (only leading/trailing are supported).
  {
    auto tp = GenerateTraceparent();
    untraced_queries.push_back(Format("SELECT /*traceparent='$0'*/ 4", tp.full));
    ASSERT_OK(conn_->Fetch(untraced_queries.back()));
  }

  // Non-traceparent leading comment followed by traceparent in the middle -- not traced.
  // The first /* */ block has no traceparent field so the leading check falls through,
  // and the second comment is not at the query end so the trailing check also misses it.
  {
    auto tp = GenerateTraceparent();
    untraced_queries.push_back(Format("/* abc */ /*traceparent='$0'*/ SELECT 5", tp.full));
    ASSERT_OK(conn_->Fetch(untraced_queries.back()));
  }

  // Traceparent is not the last comment -- the final /* abc */ has no traceparent field
  // so the trailing check finds no traceparent and returns NO_COMMENT.
  {
    auto tp = GenerateTraceparent();
    untraced_queries.push_back(Format("SELECT 6 /*traceparent='$0'*/ /* abc */", tp.full));
    ASSERT_OK(conn_->Fetch(untraced_queries.back()));
  }

  ASSERT_OK(collector_.VerifyAgainstCollectorTraces(expected_traces));
  for (const auto& q : untraced_queries) {
    ASSERT_OK(collector_.VerifyQueryNotTraced(q));
  }
}

TEST_F(DistTraceDisabledTest, TestTraceparentWhenDistTraceDisabled) {
  auto tp = GenerateTraceparent();

  // GUC SET should fail because dist tracing is not enabled.
  ASSERT_NOK_STR_CONTAINS(
      conn_->ExecuteFormat("SET yb_dist_tracecontext = 'traceparent=''$0'''", tp.full),
      "distributed tracing is not enabled. Set otel_collector_traces_endpoint flag to enable "
      "distributed tracing.");

  // Comment traceparent should be silently ignored - no warning, no error.
  const auto& warnings = CaptureWarnings();

  ASSERT_OK(conn_->FetchFormat("/*traceparent='$0'*/ SELECT 1;", tp.full));
  ASSERT_TRUE(warnings.empty());
}

// --- Executor node span tests ---
// Verifies that the per-node tracing span fires during query execution for
// scan, join, and miscellaneous executor node types.

TEST_F(DistTraceTest, TestNodeSpans) {
  ASSERT_OK(CreateTable("t", 20));
  ASSERT_OK(CreateTable("t2", 10));

  // ---- Default GUCs ----
  ASSERT_OK(VerifyExecNodeSpan("SELECT * FROM t", "Seq Scan"));
  ASSERT_OK(VerifyExecNodeSpan("SELECT * FROM t LIMIT 5", "Limit"));
  ASSERT_OK(VerifyExecNodeSpan("SELECT * FROM t ORDER BY val", "Sort"));
  ASSERT_OK(VerifyExecNodeSpan("SELECT count(*) FROM t", "Aggregate"));
  ASSERT_OK(VerifyExecNodeSpan("SELECT 1", "Result"));
  ASSERT_OK(VerifyExecNodeSpan(
      "SELECT * FROM (SELECT * FROM t LIMIT 10) sub WHERE sub.id > 5",
      "Subquery Scan"));
  ASSERT_OK(VerifyExecNodeSpan(
      "SELECT * FROM t UNION ALL SELECT * FROM t2", "Append"));
  ASSERT_OK(VerifyExecNodeSpan("SELECT * FROM generate_series(1,5)", "Function Scan"));
  ASSERT_OK(VerifyExecNodeSpan("VALUES (1,'a'), (2,'b')", "Values Scan"));
  ASSERT_OK(VerifyExecNodeSpan("SELECT generate_series(1,3)", "ProjectSet"));
  ASSERT_OK(VerifyExecNodeSpan(
      "WITH cte AS (SELECT 1 AS n) SELECT * FROM cte a, cte b", "CTE Scan"));
  ASSERT_OK(VerifyExecNodeSpan(
      "WITH RECURSIVE r(n) AS (VALUES(1) UNION ALL SELECT n+1 FROM r WHERE n<3) "
      "SELECT * FROM r",
      "Recursive Union"));
  ASSERT_OK(VerifyExecNodeSpan(
      "WITH RECURSIVE r(n) AS (VALUES(1) UNION ALL SELECT n+1 FROM r WHERE n<3) "
      "SELECT * FROM r",
      "WorkTable Scan"));
  ASSERT_OK(VerifyExecNodeSpan(
      "INSERT INTO t VALUES(999, 'test') RETURNING *", "Insert"));
  ASSERT_OK(VerifyExecNodeSpan(
      "UPDATE t SET val = 'updated' WHERE id = 999 RETURNING *", "Update"));
  ASSERT_OK(VerifyExecNodeSpan(
      "DELETE FROM t WHERE id = 999 RETURNING *", "Delete"));
  ASSERT_OK(VerifyExecNodeSpan(
      "SELECT * FROM t WHERE id = 1 FOR UPDATE", "LockRows"));
  ASSERT_OK(VerifyExecNodeSpan(
      "SELECT id, row_number() OVER() FROM t", "WindowAgg"));
  ASSERT_OK(VerifyExecNodeSpan(
      "SELECT id FROM t INTERSECT SELECT id FROM t", "SetOp"));

  // ---- enable_seqscan = off ----
  ASSERT_OK(conn_->Execute("CREATE INDEX t_val_idx ON t(val)"));
  ASSERT_OK(conn_->Execute("SET enable_seqscan = off"));
  ASSERT_OK(VerifyExecNodeSpan("SELECT * FROM t WHERE val = 'row_1'", "Index Scan"));
  ASSERT_OK(conn_->Execute("VACUUM ANALYZE t"));
  ASSERT_OK(VerifyExecNodeSpan("SELECT val FROM t WHERE val = 'row_1'", "Index Only Scan"));
  ASSERT_OK(conn_->Execute("RESET enable_seqscan"));

  // ---- enable_hashagg = off ----
  ASSERT_OK(conn_->Execute("SET enable_hashagg = off"));
  ASSERT_OK(VerifyExecNodeSpan("SELECT DISTINCT val FROM t", "Unique"));
  ASSERT_OK(VerifyExecNodeSpan("SELECT val FROM t GROUP BY val", "Group"));
  ASSERT_OK(conn_->Execute("RESET enable_hashagg"));

  // ---- enable_hashjoin = off, enable_mergejoin = off ----
  ASSERT_OK(conn_->Execute("SET enable_hashjoin = off"));
  ASSERT_OK(conn_->Execute("SET enable_mergejoin = off"));

  // Nested loop without index: inner scan gets wrapped in Material for rescanning.
  ASSERT_OK(VerifyExecNodeSpan(
      "SELECT * FROM t a JOIN t b ON a.id = b.id", "Materialize"));

  // ---- + enable_material = off ----
  ASSERT_OK(conn_->Execute("SET enable_material = off"));
  ASSERT_OK(VerifyExecNodeSpan(
      "SELECT * FROM t JOIN t2 ON t.id = t2.id", "Nested Loop"));
  ASSERT_OK(conn_->Execute("RESET enable_material"));

  // ---- transition to enable_nestloop = off, enable_mergejoin = off ----
  ASSERT_OK(conn_->Execute("RESET enable_hashjoin"));
  ASSERT_OK(conn_->Execute("SET enable_nestloop = off"));
  ASSERT_OK(VerifyExecNodeSpan(
      "SELECT * FROM t JOIN t2 ON t.id = t2.id", "Hash Join"));

  // ---- transition to enable_nestloop = off, enable_hashjoin = off ----
  ASSERT_OK(conn_->Execute("RESET enable_mergejoin"));
  ASSERT_OK(conn_->Execute("SET enable_hashjoin = off"));
  ASSERT_OK(VerifyExecNodeSpan(
      "SELECT * FROM t JOIN t2 ON t.id = t2.id", "Merge Join"));

  // ---- transition to enable_hashjoin = off, enable_mergejoin = off, enable_material = off ----
  // With an index on t(id), the planner picks YbBatchedNestLoop.
  // t_id_idx must be created after Merge Join to avoid affecting its plan.
  ASSERT_OK(conn_->Execute("RESET enable_nestloop"));
  ASSERT_OK(conn_->Execute("SET enable_mergejoin = off"));
  ASSERT_OK(conn_->Execute("SET enable_material = off"));
  ASSERT_OK(conn_->Execute("CREATE INDEX t_id_idx ON t(id)"));
  ASSERT_OK(VerifyExecNodeSpan(
      "SELECT * FROM t a JOIN t b ON a.id = b.id", "YB Batched Nested Loop"));
  ASSERT_OK(conn_->Execute("RESET enable_hashjoin"));
  ASSERT_OK(conn_->Execute("RESET enable_mergejoin"));
  ASSERT_OK(conn_->Execute("RESET enable_material"));
}

// A query failing mid-execution longjmps past ExecEndNode, so the node span
// must be closed with error status by the ExecutorRun hook's error cleanup.
TEST_F(DistTraceTest, TestNodeSpanClosedOnMidExecutionError) {
  ASSERT_OK(CreateTable("err_t", 5));

  auto tp = GenerateTraceparent();
  ASSERT_OK(conn_->ExecuteFormat(
      "SET yb_dist_tracecontext = 'traceparent=''$0'''", tp.full));

  // Fails inside the Seq Scan's ExecProcNode call, after its span is created.
  ASSERT_NOK(conn_->Fetch("SELECT 1/(id-id) FROM err_t"));

  ASSERT_OK(WaitFor(
      [&]() -> Result<bool> {
        auto scan_spans = collector_.FindSpansByNamePrefix(tp.trace_id, "Seq Scan");
        return !scan_spans.empty() &&
               scan_spans.front().status_message == "node interrupted by error";
      },
      kOtelBatchScheduleDelayMs * kTimeMultiplier * 50ms,
      "errored Seq Scan node span to appear in trace"));

  // Tracing must keep working on the same connection after the abort.
  auto tp2 = GenerateTraceparent();
  ASSERT_OK(conn_->ExecuteFormat(
      "SET yb_dist_tracecontext = 'traceparent=''$0'''", tp2.full));
  ASSERT_OK(conn_->Fetch("SELECT * FROM err_t"));
  ASSERT_OK(collector_.VerifyTraceContainsOpName(tp2.trace_id, "query"));
}

// On a mid-execution error, only nodes on the active ExecProcNode call chain
// are marked errored. A node span that is still open but idle (every call it
// ran returned normally) belongs to a subtree that finished its work before
// the failure; it must end with unset status plus a yb.ended_by_error_cleanup
// marker so the trace pinpoints the failing node instead of painting the
// whole plan tree as failed.
TEST_F(DistTraceTest, TestCompletedNodeSpanNotErroredOnLaterError) {
  ASSERT_OK(CreateTable("err_done_t", 5));

  auto tp = GenerateTraceparent();
  ASSERT_OK(conn_->ExecuteFormat(
      "SET yb_dist_tracecontext = 'traceparent=''$0'''", tp.full));

  // The Aggregate's first ExecProcNode call drains the Seq Scan to completion,
  // then the division by zero fails in the Aggregate's own projection, so the
  // Aggregate is the only node mid-call when the error fires.
  ASSERT_NOK(conn_->Fetch("SELECT 1 / (sum(id) - sum(id)) FROM err_done_t"));

  ASSERT_OK(WaitFor(
      [&]() -> Result<bool> {
        return !collector_.FindSpansByNamePrefix(tp.trace_id, "Aggregate").empty() &&
               !collector_.FindSpansByNamePrefix(tp.trace_id, "Seq Scan").empty();
      },
      kOtelBatchScheduleDelayMs * kTimeMultiplier * 50ms,
      "Aggregate and Seq Scan node spans to appear in trace"));

  auto agg_spans = collector_.FindSpansByNamePrefix(tp.trace_id, "Aggregate");
  ASSERT_EQ(agg_spans.size(), 1);
  ASSERT_EQ(agg_spans.front().status_code, otlp_trace::Status::STATUS_CODE_ERROR);
  ASSERT_EQ(agg_spans.front().status_message, "node interrupted by error");

  auto scan_spans = collector_.FindSpansByNamePrefix(tp.trace_id, "Seq Scan");
  ASSERT_EQ(scan_spans.size(), 1);
  const auto& scan_span = scan_spans.front();
  ASSERT_EQ(scan_span.status_code, otlp_trace::Status::STATUS_CODE_UNSET)
      << "completed node span marked with status message: " << scan_span.status_message;
  ASSERT_TRUE(scan_span.bool_attrs.contains("yb.ended_by_error_cleanup"))
      << "yb.ended_by_error_cleanup attribute missing on span ended by error cleanup";
}

// Node-level attributes are set while the node span is current in the OTel
// RuntimeContext (node spans never go through the scope stack), so sort.type
// must land on the Sort node span, not the enclosing execute span.
TEST_F(DistTraceTest, TestSortTypeAttributeOnSortNodeSpan) {
  ASSERT_OK(CreateTable("sort_t", 20));

  auto tp = GenerateTraceparent();
  ASSERT_OK(conn_->ExecuteFormat(
      "SET yb_dist_tracecontext = 'traceparent=''$0'''", tp.full));
  ASSERT_OK(conn_->Fetch("SELECT * FROM sort_t ORDER BY val"));

  ASSERT_OK(WaitFor(
      [&]() -> Result<bool> {
        return collector_.HasSpanWithName(tp.trace_id, "Sort");
      },
      kOtelBatchScheduleDelayMs * kTimeMultiplier * 30ms,
      "Sort node span to appear in trace"));

  auto sort_span = collector_.FindSpanByNamePrefix(tp.trace_id, "Sort");
  ASSERT_TRUE(sort_span.has_value()) << "Sort span not found";
  ASSERT_TRUE(sort_span->str_attrs.contains("sort.type"))
      << "sort.type attribute missing on Sort node span";

  auto execute_span = collector_.FindSpanByNamePrefix(tp.trace_id, "execute");
  ASSERT_TRUE(execute_span.has_value()) << "execute span not found";
  ASSERT_FALSE(execute_span->str_attrs.contains("sort.type"))
      << "sort.type attribute leaked onto the execute span";
}

TEST_F(DistTraceTest, TestExtendedQueryProtocolComment) {
  auto ext_conn = ASSERT_RESULT(Connect(false /* simple_query_protocol */));
  auto tp = GenerateTraceparent();

  auto query = Format("/*traceparent='$0'*/ SELECT 1", tp.full);
  ASSERT_OK(ext_conn.Fetch(query));

  ASSERT_OK(collector_.VerifyAgainstCollectorTraces({
      MakeExpectedTrace(query, tp.trace_id,
          {{SpanType::kRoot, 1},
           {SpanType::kExtParse, 1},
           {SpanType::kParse, 1},
           {SpanType::kRewrite, 1},
           {SpanType::kExtBind, 1},
           {SpanType::kPlan, 1},
           {SpanType::kExtDescribe, 1},
           {SpanType::kExtExecute, 1},
           {SpanType::kExecute, 1},
           {SpanType::kExtSync, 1},
           {SpanType::kCommit, 1}}),
  }));
}

TEST_F(DistTraceTest, TestExtendedQueryProtocolGuc) {
  auto ext_conn = ASSERT_RESULT(Connect(false /* simple_query_protocol */));
  auto tp = GenerateTraceparent();

  ASSERT_OK(ext_conn.Execute(
      Format("SET yb_dist_tracecontext = 'traceparent=''$0'''", tp.full)));

  auto query = "SELECT 1";
  ASSERT_OK(ext_conn.Fetch(query));

  ASSERT_OK(collector_.VerifyAgainstCollectorTraces({
      MakeExpectedTrace(query, tp.trace_id,
          {{SpanType::kRoot, 1},
           {SpanType::kExtParse, 1},
           {SpanType::kParse, 1},
           {SpanType::kRewrite, 1},
           {SpanType::kExtBind, 1},
           {SpanType::kPlan, 1},
           {SpanType::kExtDescribe, 1},
           {SpanType::kExtExecute, 1},
           {SpanType::kExecute, 1},
           {SpanType::kExtSync, 1},
           {SpanType::kCommit, 1}}),
  }));
}

// The comment traceparent is part of the stored statement text, so every later
// Bind/Execute/Sync cycle is parented to it too, regardless of the sample rate.
TEST_F(DistTraceTest, TestExtendedQueryProtocolPreparedStatementReuse) {
  auto ext_conn = ASSERT_RESULT(Connect(false /* simple_query_protocol */));
  auto tp = GenerateTraceparent();
  const auto query = Format("/*traceparent='$0'*/ SELECT 1", tp.full);

  ASSERT_OK(ext_conn.Prepare("stmt", query));
  for (int i = 0; i < 3; ++i) {
    ASSERT_OK(ext_conn.FetchPrepared("stmt"));
  }

  ASSERT_OK(collector_.VerifySpanCountInTrace(tp.trace_id, "ext.parse", 1));
  ASSERT_OK(collector_.VerifySpanCountInTrace(tp.trace_id, "ext.bind", 3));
  ASSERT_OK(collector_.VerifySpanCountInTrace(tp.trace_id, "ext.execute", 3));
  ASSERT_OK(collector_.VerifySpanCountInTrace(tp.trace_id, "query", 4));
  ASSERT_EQ(collector_.NumTraces(), 1);
  ASSERT_EQ(collector_.CountSpansInTrace(tp.trace_id, "query"), 4);

  // Parse and each execution are separate cycles, each under its own root.
  const auto parse_root_id =
      collector_.FindSpansByName(tp.trace_id, "ext.parse")[0].parent_span_id;
  std::unordered_set<std::string> bind_roots, execute_roots;
  for (const auto& span : collector_.FindSpansByName(tp.trace_id, "ext.bind")) {
    ASSERT_NE(span.parent_span_id, parse_root_id);
    bind_roots.insert(span.parent_span_id);
  }
  for (const auto& span : collector_.FindSpansByName(tp.trace_id, "ext.execute")) {
    execute_roots.insert(span.parent_span_id);
  }
  ASSERT_EQ(bind_roots.size(), 3);
  ASSERT_EQ(bind_roots, execute_roots);

  // Dropping the statement frees the stored span context with the plan source.
  ASSERT_OK(ext_conn.Execute("DEALLOCATE stmt"));
  ASSERT_OK(ext_conn.Fetch("SELECT 2"));
}

// With a sampled GUC set, sampling is not consulted: every cycle gets its own root under the
// GUC parent.
TEST_F(DistTraceTest, TestExtendedQueryProtocolGucTracesEveryCycle) {
  auto ext_conn = ASSERT_RESULT(Connect(false /* simple_query_protocol */));
  auto tp = GenerateTraceparent();
  ASSERT_OK(ext_conn.ExecuteFormat("SET yb_dist_tracecontext = 'traceparent=''$0'''", tp.full));
  constexpr size_t kNumExecutions = 2;

  ASSERT_OK(ext_conn.Prepare("stmt", "SELECT 3"));
  ASSERT_OK(collector_.VerifySpanCountInTrace(tp.trace_id, "ext.parse", 1));

  for (size_t i = 0; i < kNumExecutions; ++i) {
    ASSERT_OK(ext_conn.FetchPrepared("stmt"));
  }

  ASSERT_OK(collector_.VerifySpanCountInTrace(tp.trace_id, "ext.bind", kNumExecutions));
  ASSERT_OK(collector_.VerifySpanCountInTrace(tp.trace_id, "ext.execute", kNumExecutions));
  ASSERT_OK(collector_.VerifySpanCountInTrace(tp.trace_id, "query", 1 + kNumExecutions));
  for (const auto& root : collector_.FindSpansByName(tp.trace_id, "query")) {
    ASSERT_EQ(root.parent_span_id, tp.span_id);
    ASSERT_EQ(root.query_text, "SELECT 3");
  }
}

// Sampling is off by default: queries without a traceparent produce no trace.
TEST_F(DistTraceTest, TestNoSamplingByDefault) {
  auto ext_conn = ASSERT_RESULT(Connect(false /* simple_query_protocol */));
  ASSERT_OK(conn_->Fetch("SELECT 4"));
  ASSERT_OK(ext_conn.Prepare("stmt", "SELECT 5"));
  ASSERT_OK(ext_conn.FetchPrepared("stmt"));
  ASSERT_OK(collector_.VerifyNoTracesEmitted());
}

// A Bind+Execute+Sync batch draws once. Without that, a dropped Bind lets Execute draw again
// and a winning second draw yields a trace with ext.execute but no ext.bind.
TEST_F(DistTraceTest, TestOneSampleDrawPerCycle) {
  auto ext_conn = ASSERT_RESULT(Connect(false /* simple_query_protocol */));
  constexpr size_t kNumExecutions = 40;

  ASSERT_OK(SetSampleRate("0.5"));
  ASSERT_OK(ext_conn.Prepare("stmt", "SELECT 18"));
  for (size_t i = 0; i < kNumExecutions; ++i) {
    ASSERT_OK(ext_conn.FetchPrepared("stmt"));
  }

  ASSERT_OK(collector_.WaitForTracesWithQueryText("SELECT 18", 1));
  size_t traces_with_execute = 0;
  for (const auto& trace_id : collector_.TraceIds()) {
    if (collector_.CountSpansInTrace(trace_id, "ext.execute") > 0) {
      ++traces_with_execute;
      ASSERT_EQ(collector_.CountSpansInTrace(trace_id, "ext.bind"), 1) << trace_id;
    }
  }
  ASSERT_GE(traces_with_execute, 1);
}

// A traceparent whose sampled flag is clear (-00) means the caller is not tracing: no trace
// through the GUC or a comment. The GUC keeps its priority, so a -00 GUC also silences a
// sampled comment traceparent.
TEST_F(DistTraceTest, TestUnsampledTraceparentNotTraced) {
  auto tp = GenerateTraceparentWithFlags("00");
  ASSERT_OK(conn_->ExecuteFormat("SET yb_dist_tracecontext = 'traceparent=''$0'''", tp.full));
  ASSERT_OK(conn_->Fetch("SELECT 14"));
  ASSERT_OK(conn_->Execute("RESET yb_dist_tracecontext"));
  auto query = Format("/*traceparent='$0'*/ SELECT 15", tp.full);
  ASSERT_OK(conn_->Fetch(query));

  ASSERT_OK(conn_->ExecuteFormat("SET yb_dist_tracecontext = 'traceparent=''$0'''", tp.full));
  const auto& warnings = CaptureWarnings();
  auto sampled_tp = GenerateTraceparent();
  ASSERT_OK(conn_->Fetch(Format("/*traceparent='$0'*/ SELECT 24", sampled_tp.full)));
  ASSERT_OK(collector_.VerifyNoTracesEmitted());
  ASSERT_EQ(warnings.size(), 1);
  ASSERT_STR_CONTAINS(warnings.back(), "yb_dist_tracecontext GUC takes priority");
}

// The rate is a runtime tserver flag; a change reaches sessions that are already open.
TEST_F(DistTraceTest, TestSampleRateFlagChangeReachesOpenSession) {
  ASSERT_OK(SetSampleRate("1"));
  ASSERT_OK(conn_->Fetch("SELECT 6"));
  ASSERT_RESULT(collector_.WaitForTraceWithQueryText("SELECT 6"));

  ASSERT_OK(SetSampleRate("0"));
  ASSERT_OK(conn_->Fetch("SELECT 7"));
  ASSERT_OK(collector_.VerifyQueryNotTraced("SELECT 7"));
}

// --- Sampling tests: rate 1, so every traceparent-less cycle is traced ---

class DistTraceSamplingTest : public DistTraceTest {
 protected:
  void ConfigureDistTraceOptions(ExternalMiniClusterOptions* options) override {
    DistTraceTest::ConfigureDistTraceOptions(options);
    options->extra_tserver_flags.push_back("--ysql_yb_dist_trace_sample_rate=1");
  }
};

// A sampled root starts a new trace: no parent.
TEST_F(DistTraceSamplingTest, TestSimpleQuerySampled) {
  ASSERT_OK(conn_->Fetch("SELECT 8"));
  auto trace = ASSERT_RESULT(collector_.WaitForTraceWithQueryText("SELECT 8"));
  ASSERT_OK(collector_.VerifyTraceContainsOpName(trace.trace_id, "execute"));
  auto root = collector_.FindRootSpan(trace.trace_id);
  ASSERT_TRUE(root.has_value());
  ASSERT_TRUE(root->parent_span_id.empty());
}

// Parse and each sampled execution are separate traces; every root carries the query text.
TEST_F(DistTraceSamplingTest, TestPreparedStatementExecutionsAreSeparateTraces) {
  auto ext_conn = ASSERT_RESULT(Connect(false /* simple_query_protocol */));
  const std::string query = "SELECT 9";
  constexpr size_t kNumExecutions = 3;

  ASSERT_OK(ext_conn.Prepare("stmt", query));
  auto parse_trace = ASSERT_RESULT(collector_.WaitForTraceWithQueryText(query));
  ASSERT_OK(collector_.VerifySpanCountInTrace(parse_trace.trace_id, "ext.parse", 1));

  for (size_t i = 0; i < kNumExecutions; ++i) {
    ASSERT_OK(ext_conn.FetchPrepared("stmt"));
  }

  auto traces = ASSERT_RESULT(collector_.WaitForTracesWithQueryText(query, 1 + kNumExecutions));
  size_t num_parses = 0, num_executions = 0;
  for (const auto& trace : traces) {
    auto root = collector_.FindRootSpan(trace.trace_id);
    ASSERT_TRUE(root.has_value());
    ASSERT_TRUE(root->parent_span_id.empty());
    ASSERT_EQ(collector_.CountSpansInTrace(trace.trace_id, "query"), 1);
    if (collector_.CountSpansInTrace(trace.trace_id, "ext.parse") == 1) {
      ++num_parses;
      ASSERT_EQ(collector_.CountSpansInTrace(trace.trace_id, "ext.bind"), 0);
    } else {
      ++num_executions;
      ASSERT_OK(collector_.VerifySpanCountInTrace(trace.trace_id, "ext.bind", 1));
      ASSERT_OK(collector_.VerifySpanCountInTrace(trace.trace_id, "ext.execute", 1));
    }
  }
  ASSERT_EQ(num_parses, 1);
  ASSERT_EQ(num_executions, kNumExecutions);
}

// A comment traceparent in the stored statement text parents every execution.
TEST_F(DistTraceSamplingTest, TestCommentTraceparentParentsExecutions) {
  auto ext_conn = ASSERT_RESULT(Connect(false /* simple_query_protocol */));
  auto tp = GenerateTraceparent();
  constexpr size_t kNumExecutions = 2;

  ASSERT_OK(ext_conn.Prepare("stmt", Format("/*traceparent='$0'*/ SELECT 10", tp.full)));
  ASSERT_OK(collector_.VerifySpanCountInTrace(tp.trace_id, "ext.parse", 1));
  const auto parse_root_id =
      collector_.FindSpansByName(tp.trace_id, "ext.parse")[0].parent_span_id;

  for (size_t i = 0; i < kNumExecutions; ++i) {
    ASSERT_OK(ext_conn.FetchPrepared("stmt"));
  }

  ASSERT_OK(collector_.VerifySpanCountInTrace(tp.trace_id, "query", 1 + kNumExecutions));
  ASSERT_OK(collector_.VerifySpanCountInTrace(tp.trace_id, "ext.execute", kNumExecutions));
  size_t num_executions = 0;
  for (const auto& root : collector_.FindSpansByName(tp.trace_id, "query")) {
    ASSERT_EQ(root.parent_span_id, tp.span_id);
    if (root.span_id == parse_root_id) {
      continue;
    }
    ++num_executions;
    size_t binds = 0, executes = 0;
    for (const auto& child : collector_.FindSpansByParent(tp.trace_id, root.span_id)) {
      binds += child.op_name == "ext.bind";
      executes += child.op_name == "ext.execute";
    }
    ASSERT_EQ(binds, 1);
    ASSERT_EQ(executes, 1);
  }
  ASSERT_EQ(num_executions, kNumExecutions);
}

// With sampling on, a -00 traceparent still means no trace: the caller's decision is honoured
// and the query is not drawn. A query without a traceparent on the same session is sampled.
TEST_F(DistTraceSamplingTest, TestUnsampledTraceparentNotSampled) {
  auto tp = GenerateTraceparentWithFlags("00");
  ASSERT_OK(conn_->ExecuteFormat("SET yb_dist_tracecontext = 'traceparent=''$0'''", tp.full));
  ASSERT_OK(conn_->Fetch("SELECT 16"));
  ASSERT_OK(conn_->Execute("RESET yb_dist_tracecontext"));
  auto query = Format("/*traceparent='$0'*/ SELECT 17", tp.full);
  ASSERT_OK(conn_->Fetch(query));
  ASSERT_OK(conn_->Fetch("SELECT 25"));

  ASSERT_OK(collector_.WaitForTraceWithQueryText("SELECT 25"));
  ASSERT_OK(collector_.VerifyQueryNotTraced("SELECT 16"));
  ASSERT_OK(collector_.VerifyQueryNotTraced(query));
  ASSERT_EQ(collector_.CountSpansInTrace(tp.trace_id, "query"), 0);
}

// A row-limited Execute suspends the portal. The first cycle has Bind+Execute, each later
// Execute+Sync is its own cycle: a separate trace with the query text and no Bind.
TEST_F(DistTraceSamplingTest, TestSuspendedPortalExecuteCyclesAreSeparateTraces) {
  const std::string query = "SELECT g FROM generate_series(1, 8) g";
  constexpr size_t kNumFetches = 4;
  RawPgConn raw;
  ASSERT_OK(raw.Connect(cluster_->ysql_hostport(0), PGConnSettings::kDefaultUser, "yugabyte"));
  // Portals do not survive the end of a transaction.
  ASSERT_OK(raw.SimpleQuery("BEGIN"));

  ASSERT_OK(raw.Parse("stmt", query));
  auto parse_trace = ASSERT_RESULT(collector_.WaitForTraceWithQueryText(query));
  ASSERT_OK(collector_.VerifySpanCountInTrace(parse_trace.trace_id, "ext.parse", 1));

  ASSERT_OK(raw.BindExecute("ptl", "stmt", 2));
  for (size_t i = 1; i < kNumFetches; ++i) {
    ASSERT_OK(raw.Execute("ptl", 2));
  }
  ASSERT_OK(raw.SimpleQuery("COMMIT"));

  auto traces = ASSERT_RESULT(collector_.WaitForTracesWithQueryText(query, 1 + kNumFetches));
  size_t num_binds = 0, num_executes = 0;
  for (const auto& trace : traces) {
    auto root = collector_.FindRootSpan(trace.trace_id);
    ASSERT_TRUE(root.has_value());
    ASSERT_TRUE(root->parent_span_id.empty());
    if (trace.trace_id == parse_trace.trace_id) {
      continue;
    }
    ASSERT_OK(collector_.VerifySpanCountInTrace(trace.trace_id, "ext.execute", 1));
    num_executes += collector_.CountSpansInTrace(trace.trace_id, "ext.execute");
    num_binds += collector_.CountSpansInTrace(trace.trace_id, "ext.bind");
  }
  ASSERT_EQ(num_executes, kNumFetches);
  ASSERT_EQ(num_binds, 1);
}

// Connections the tserver opens internally (tserver-key auth) are not sampled; a traceparent
// they carry is still honored.
TEST_F(DistTraceSamplingTest, TestInternalConnectionNotSampled) {
  auto* ts = cluster_->tserver_daemons()[0];
  auto auth_key = ASSERT_RESULT(GetPostgresAuthKey(ts));
  auto internal = ASSERT_RESULT(CreateInternalPGConnBuilder(
      HostPort(ts->bind_host(), ts->ysql_port()), "yugabyte", PGConnSettings::kDefaultUser,
      auth_key, /* deadline= */ std::nullopt).Connect());

  ASSERT_OK(internal.Fetch("SELECT 21"));
  ASSERT_OK(collector_.VerifyQueryNotTraced("SELECT 21"));

  auto tp = GenerateTraceparent();
  ASSERT_OK(internal.ExecuteFormat("SET yb_dist_tracecontext = 'traceparent=''$0'''", tp.full));
  ASSERT_OK(internal.Fetch("SELECT 22"));
  ASSERT_OK(collector_.VerifyTraceContainsOpName(tp.trace_id, "query"));
}

class DistTraceSamplingConnMgrTest : public DistTraceSamplingTest {
 protected:
  void ConfigureDistTraceOptions(ExternalMiniClusterOptions* options) override {
    DistTraceSamplingTest::ConfigureDistTraceOptions(options);
    options->enable_ysql_conn_mgr = true;
  }
};

// Conn-mgr backends authenticate with the tserver key like internal connections, but their
// client queries are sampled.
TEST_F(DistTraceSamplingConnMgrTest,
       YB_DISABLE_TEST_IN_SANITIZERS_OR_MAC(TestSimpleQuerySampledViaConnMgr)) {
  ASSERT_OK(conn_->Fetch("SELECT 23"));
  auto trace = ASSERT_RESULT(collector_.WaitForTraceWithQueryText("SELECT 23"));
  auto root = collector_.FindRootSpan(trace.trace_id);
  ASSERT_TRUE(root.has_value());
  ASSERT_TRUE(root->parent_span_id.empty());
}

// --- SPI tracing tests ---
// Verifies that SQL executed via the Server Programming Interface (SPI) - the
// internal API used by PL/pgSQL functions and triggers - produces "spi.query"
// child spans when distributed tracing is active.

// Basic check: a PL/pgSQL function with a single SPI query produces one
// "spi.query" span under the root trace.
TEST_F(DistTraceTest, TestSpiTracingBasic) {
  ASSERT_OK(CreateTable("yb_spi_basic_t", 1));
  ASSERT_OK(conn_->Execute(
      "CREATE OR REPLACE FUNCTION yb_spi_trace_basic() RETURNS integer AS $$"
      " DECLARE v integer;"
      " BEGIN"
      "   SELECT id INTO v FROM yb_spi_basic_t;"
      "   RETURN v;"
      " END;"
      " $$ LANGUAGE plpgsql"));

  auto tp = GenerateTraceparent();
  ASSERT_OK(conn_->ExecuteFormat("SET yb_dist_tracecontext = 'traceparent=''$0'''", tp.full));
  ASSERT_OK(conn_->Fetch("SELECT yb_spi_trace_basic()"));

  ASSERT_OK(collector_.VerifyTraceContainsOpName(tp.trace_id, "spi.query"));

  // The spi.query span should carry the SQL executed via SPI in its
  // "spi.query.text" attribute. plpgsql strips the "INTO v" target, so the
  // recorded statement still contains the "yb_spi_basic_t" it ran against.
  auto spi_span = collector_.FindSpanByNamePrefix(tp.trace_id, "spi.query");
  ASSERT_TRUE(spi_span.has_value()) << "spi.query span not found";
  auto statement_it = spi_span->str_attrs.find("spi.query.text");
  ASSERT_NE(statement_it, spi_span->str_attrs.end())
      << "spi.query.text attribute missing on spi.query span";
  ASSERT_STR_CONTAINS(statement_it->second, "yb_spi_basic_t");
}

// Verifies that a function making N SPI calls produces at least N "spi.query" spans.
TEST_F(DistTraceTest, TestSpiTracingMultipleQueriesProduceMultipleSpans) {
  ASSERT_OK(CreateTable("yb_spi_multi_t", 3));
  ASSERT_OK(conn_->Execute(
      "CREATE OR REPLACE FUNCTION yb_spi_trace_multi() RETURNS void AS $$"
      " DECLARE v integer;"
      " BEGIN"
      "   SELECT id INTO v FROM yb_spi_multi_t WHERE id = 1;"
      "   SELECT id INTO v FROM yb_spi_multi_t WHERE id = 2;"
      "   SELECT id INTO v FROM yb_spi_multi_t WHERE id = 3;"
      " END;"
      " $$ LANGUAGE plpgsql"));

  auto tp = GenerateTraceparent();
  ASSERT_OK(conn_->ExecuteFormat("SET yb_dist_tracecontext = 'traceparent=''$0'''", tp.full));
  ASSERT_OK(conn_->Fetch("SELECT yb_spi_trace_multi()"));

  ASSERT_OK(VerifySpiSpanCount(tp.trace_id, 3));
}

// Verifies that nested PL/pgSQL functions each produce "spi.query" spans,
// all under the same root trace.
TEST_F(DistTraceTest, TestSpiTracingNestedFunctions) {
  ASSERT_OK(CreateTable("yb_spi_nested_t", 1));
  ASSERT_OK(conn_->Execute(
      "CREATE OR REPLACE FUNCTION yb_spi_trace_inner() RETURNS integer AS $$"
      " DECLARE v integer;"
      " BEGIN"
      "   SELECT id INTO v FROM yb_spi_nested_t;"
      "   RETURN v;"
      " END;"
      " $$ LANGUAGE plpgsql"));
  ASSERT_OK(conn_->Execute(
      "CREATE OR REPLACE FUNCTION yb_spi_trace_outer() RETURNS integer AS $$"
      " DECLARE v integer;"
      " BEGIN"
      "   SELECT yb_spi_trace_inner() INTO v FROM yb_spi_nested_t;"
      "   RETURN v;"
      " END;"
      " $$ LANGUAGE plpgsql"));

  auto tp = GenerateTraceparent();
  ASSERT_OK(conn_->ExecuteFormat("SET yb_dist_tracecontext = 'traceparent=''$0'''", tp.full));
  ASSERT_OK(conn_->Fetch("SELECT yb_spi_trace_outer()"));

  // Outer function: 1 spi.query for "SELECT yb_spi_trace_inner() INTO v FROM yb_spi_nested_t"
  // Inner function: 1 spi.query for "SELECT id INTO v FROM yb_spi_nested_t"
  ASSERT_OK(VerifySpiSpanCount(tp.trace_id, 2));
}

// Verifies that a trigger body executing SQL via SPI produces "spi.query" spans.
TEST_F(DistTraceTest, TestSpiTracingTrigger) {
  ASSERT_OK(conn_->Execute("CREATE TABLE yb_spi_trig_tbl(val integer)"));
  ASSERT_OK(conn_->Execute(
      "CREATE OR REPLACE FUNCTION yb_spi_trig_fn() RETURNS trigger AS $$"
      " DECLARE v integer;"
      " BEGIN"
      "   SELECT count(*) INTO v FROM yb_spi_trig_tbl;"
      "   RETURN NEW;"
      " END;"
      " $$ LANGUAGE plpgsql"));
  ASSERT_OK(conn_->Execute(
      "CREATE TRIGGER yb_spi_trig"
      " AFTER INSERT ON yb_spi_trig_tbl"
      " FOR EACH ROW EXECUTE FUNCTION yb_spi_trig_fn()"));

  auto tp = GenerateTraceparent();
  ASSERT_OK(conn_->ExecuteFormat("SET yb_dist_tracecontext = 'traceparent=''$0'''", tp.full));
  ASSERT_OK(conn_->Execute("INSERT INTO yb_spi_trig_tbl VALUES (1)"));

  ASSERT_OK(collector_.VerifyTraceContainsOpName(tp.trace_id, "spi.query"));
}

// Verifies that a PL/pgSQL EXCEPTION block catching a failed SPI query does not
// corrupt tracing state: the connection must remain traceable afterward.
TEST_F(DistTraceTest, TestSpiTracingErrorHandledGracefully) {
  ASSERT_OK(conn_->Execute(
      "CREATE OR REPLACE FUNCTION yb_spi_trace_caught_error() RETURNS text AS $$"
      " BEGIN"
      "   PERFORM 1/0;"
      "   RETURN 'no_error';"
      " EXCEPTION WHEN division_by_zero THEN"
      "   RETURN 'caught';"
      " END;"
      " $$ LANGUAGE plpgsql"));

  auto tp = GenerateTraceparent();
  ASSERT_OK(conn_->ExecuteFormat("SET yb_dist_tracecontext = 'traceparent=''$0'''", tp.full));
  auto result = ASSERT_RESULT(conn_->FetchRow<std::string>(
      "SELECT yb_spi_trace_caught_error()"));
  ASSERT_EQ(result, "caught");

  // Verify that subsequent tracing still works after the caught SPI error.
  auto tp2 = GenerateTraceparent();
  ASSERT_OK(conn_->ExecuteFormat("SET yb_dist_tracecontext = 'traceparent=''$0'''", tp2.full));
  ASSERT_OK(conn_->Fetch("SELECT 1"));
  ASSERT_OK(collector_.VerifyTraceContainsOpName(tp2.trace_id, "query"));
}

// Verifies that get_cached_plan and execute appear as child spans of spi.query.
TEST_F(DistTraceTest, TestSpiTracingChildSpans) {
  ASSERT_OK(CreateTable("yb_spi_child_t", 1));
  ASSERT_OK(conn_->Execute(
      "CREATE OR REPLACE FUNCTION yb_spi_trace_child_spans() RETURNS integer AS $$"
      " DECLARE v integer;"
      " BEGIN"
      "   SELECT id INTO v FROM yb_spi_child_t;"
      "   RETURN v;"
      " END;"
      " $$ LANGUAGE plpgsql"));

  auto tp = GenerateTraceparent();
  ASSERT_OK(conn_->ExecuteFormat("SET yb_dist_tracecontext = 'traceparent=''$0'''", tp.full));
  ASSERT_OK(conn_->Fetch("SELECT yb_spi_trace_child_spans()"));

  ASSERT_OK(VerifySpiQueryChildSpans(tp.trace_id));

}

TEST_F(DistTraceTest, TestSharedMemoryPerformSpanForRead) {
  static constexpr auto kTableName = "shmem_read_test";
  ASSERT_OK(CreateTable(kTableName, 5));

  auto tp = GenerateTraceparent();
  ASSERT_OK(conn_->ExecuteFormat(
      "SET yb_dist_tracecontext = 'traceparent=''$0'''", tp.full));

  ASSERT_OK(conn_->FetchFormat("SELECT * FROM $0", kTableName));

  auto span = ASSERT_RESULT(WaitForSpanWithTableName(
      tp.trace_id, kSharedMemoryPerformSpanName, kTableName));
  ASSERT_EQ(span.op_name, kSharedMemoryPerformSpanName);
  ASSERT_TRUE(span.status_message.empty()) << span.status_message;
  auto table_names_it = span.str_attrs.find("rpc.table_names");
  ASSERT_NE(table_names_it, span.str_attrs.end())
      << "rpc.table_names attribute missing on shared memory span";
  ASSERT_STR_CONTAINS(table_names_it->second, kTableName);
  // Trace-tagged request fields are drained onto the shmem span by hand, not by a proxy stub.
  ASSERT_EQ(span.str_attrs["req.ops.*.read.table_id"], ASSERT_RESULT(FetchYbTableId(kTableName)));
}

TEST_F(DistTraceTest, TestSharedMemoryPerformSpanForWrite) {
  static constexpr auto kTableName = "shmem_write_test";
  ASSERT_OK(CreateTable(kTableName, 1));

  auto tp = GenerateTraceparent();
  ASSERT_OK(conn_->ExecuteFormat(
      "SET yb_dist_tracecontext = 'traceparent=''$0'''", tp.full));

  ASSERT_OK(conn_->ExecuteFormat(
      "INSERT INTO $0 SELECT g, 'traced_insert' FROM generate_series(100, 104) g", kTableName));

  auto span = ASSERT_RESULT(WaitForSpanWithTableName(
      tp.trace_id, kSharedMemoryPerformSpanName, kTableName));
  ASSERT_EQ(span.op_name, kSharedMemoryPerformSpanName);
  ASSERT_TRUE(span.status_message.empty()) << span.status_message;
  auto table_names_it = span.str_attrs.find("rpc.table_names");
  ASSERT_NE(table_names_it, span.str_attrs.end())
      << "rpc.table_names attribute missing on shared memory span";
  ASSERT_STR_CONTAINS(table_names_it->second, kTableName);
  // The five write ops share one table_id, so the merged attribute holds just that value.
  ASSERT_EQ(
      span.str_attrs["req.ops.*.write.table_id"], ASSERT_RESULT(FetchYbTableId(kTableName)));
}

TEST_F(DistTraceRpcTest, TestRpcSpans) {
  ASSERT_OK(CreateTable("rpc_test", 5));

  auto tp = GenerateTraceparent();
  ASSERT_OK(conn_->ExecuteFormat(
      "SET yb_dist_tracecontext = 'traceparent=''$0'''", tp.full));

  ASSERT_OK(conn_->Fetch("SELECT * FROM rpc_test"));

  // An RPC span (e.g. "rpc yb.tserver.PgClientService.Perform") should appear
  // as a child of one of the query execution spans.
  ASSERT_OK(WaitFor(
      [&]() -> Result<bool> {
        return collector_.HasSpanWithNamePrefix(tp.trace_id, "rpc ");
      },
      kOtelBatchScheduleDelayMs * kTimeMultiplier * 50ms,
      "RPC span to appear in trace"));
}

// Runs a traced SELECT and a traced CREATE TABLE, and checks that the Perform span on TabletServer
// is a child of the ysql client span, and the master RPC span a child of the tserver client span.
TEST_F(DistTraceRpcTest, TestRpcSpanReachesTabletServerAndMaster) {
  ASSERT_OK(CreateTable("rpc_crossing_test", 5));

  auto tp = GenerateTraceparent();
  ASSERT_OK(conn_->ExecuteFormat(
      "SET yb_dist_tracecontext = 'traceparent=''$0'''", tp.full));
  ASSERT_OK(conn_->Fetch("SELECT * FROM rpc_crossing_test"));

  auto server_span = ASSERT_RESULT(collector_.WaitForRemoteChildSpan(
      tp.trace_id, "rpc yb.tserver.PgClientService.Perform",
      "ysql" /* client_service */, "TabletServer" /* server_service */));

  ASSERT_EQ(server_span.str_attrs["rpc.system"], "yb_rpc");

  // The generated proxy stub drains the request's trace-tagged fields onto the client span.
  const auto table_id = ASSERT_RESULT(FetchYbTableId("rpc_crossing_test"));
  ASSERT_OK(WaitForSpanWithAttr(
      tp.trace_id, "rpc yb.tserver.PgClientService.Perform", "req.ops.*.read.table_id",
      table_id));

  // The tserver's Read to the tablet carries tablet_id, a bytes field emitted as text.
  const auto tablet_ids = ASSERT_RESULT(FetchTabletIds("rpc_crossing_test"));
  ASSERT_FALSE(tablet_ids.empty());
  auto read_span = ASSERT_RESULT(WaitForSpanWithAttr(
      tp.trace_id, "rpc yb.tserver.TabletServerService.Read", "req.tablet_id",
      [&tablet_ids](const std::string& tablet_id) {
        return std::find(tablet_ids.begin(), tablet_ids.end(), tablet_id) != tablet_ids.end();
      }));
  ASSERT_EQ(read_span.service_name, "TabletServer");
  ASSERT_EQ(read_span.str_attrs["rpc.table_names"], Format("rpc_crossing_test($0)", table_id));

  // A bulk insert is one Perform with many write ops on the same table; the per-op table_id tags
  // merge into one attribute holding the single distinct id. The tserver's Write to the tablet
  // carries rpc.table_names like its Read does.
  ASSERT_OK(conn_->Execute(
      "INSERT INTO rpc_crossing_test SELECT g, 'bulk' FROM generate_series(1000, 1099) g"));
  ASSERT_OK(WaitForSpanWithAttr(
      tp.trace_id, "rpc yb.tserver.PgClientService.Perform", "req.ops.*.write.table_id",
      table_id));
  ASSERT_OK(WaitForSpanWithAttr(
      tp.trace_id, "rpc yb.tserver.TabletServerService.Write", "rpc.table_names",
      Format("rpc_crossing_test($0)", table_id)));

  // CREATE TABLE runs the master RPC synchronously on the tserver's handler thread.
  ASSERT_OK(conn_->Execute(
      "CREATE TABLE master_crossing_test (id int PRIMARY KEY, val text)"));

  ASSERT_OK(collector_.WaitForRemoteChildSpan(
      tp.trace_id, "rpc yb.master.",
      "TabletServer" /* client_service */, "Master" /* server_service */));

  // Only colocated reads embed the index as index_request (a regular table scans the index as
  // its own read op); the tserver resolves the index name from its table cache for the Read span.
  ASSERT_OK(conn_->Execute("CREATE TABLEGROUP rpc_crossing_tg"));
  ASSERT_OK(conn_->Execute(
      "CREATE TABLE rpc_crossing_coloc (id int, val text) TABLEGROUP rpc_crossing_tg"));
  ASSERT_OK(conn_->Execute("INSERT INTO rpc_crossing_coloc VALUES (1, 'row_1')"));
  ASSERT_OK(conn_->Execute("CREATE INDEX rpc_crossing_coloc_val_idx ON rpc_crossing_coloc(val)"));
  const auto coloc_table_id = ASSERT_RESULT(FetchYbTableId("rpc_crossing_coloc"));
  const auto index_id = ASSERT_RESULT(FetchYbTableId("rpc_crossing_coloc_val_idx"));
  auto tp_idx = GenerateTraceparent();
  ASSERT_OK(conn_->ExecuteFormat(
      "SET yb_dist_tracecontext = 'traceparent=''$0'''", tp_idx.full));
  ASSERT_OK(conn_->Execute("SET enable_seqscan = off"));
  ASSERT_OK(conn_->Fetch("SELECT * FROM rpc_crossing_coloc WHERE val = 'row_1'"));
  ASSERT_OK(WaitForSpanWithAttr(
      tp_idx.trace_id, "rpc yb.tserver.TabletServerService.Read", "rpc.table_names",
      Format("rpc_crossing_coloc($0), rpc_crossing_coloc_val_idx($1)", coloc_table_id, index_id)));
}

// Runs a traced INSERT with TEST_perform_async_error set, which fails Perform after its handler
// returned success, and checks that the Perform span on TabletServer reports that error.
TEST_F(DistTraceRpcTest, TestRpcPerformSpanReportsAsyncError) {
  static constexpr auto kTableName = "rpc_async_error_test";
  ASSERT_OK(CreateTable(kTableName, 1));

  auto tp = GenerateTraceparent();
  ASSERT_OK(conn_->ExecuteFormat(
      "SET yb_dist_tracecontext = 'traceparent=''$0'''", tp.full));

  ASSERT_OK(cluster_->SetFlagOnTServers("TEST_perform_async_error", "true"));
  ASSERT_NOK(conn_->ExecuteFormat("INSERT INTO $0 VALUES (100, 'failed')", kTableName));
  ASSERT_OK(cluster_->SetFlagOnTServers("TEST_perform_async_error", "false"));

  ASSERT_OK(WaitFor(
      [&]() -> Result<bool> {
        for (const auto& span : collector_.FindSpansByNamePrefix(
                 tp.trace_id, "rpc yb.tserver.PgClientService.Perform")) {
          if (span.service_name == "TabletServer" &&
              span.status_code == otlp_trace::Status::STATUS_CODE_ERROR &&
              span.status_message.find("TEST_perform_async_error") != std::string::npos) {
            return true;
          }
        }
        return false;
      },
      kOtelBatchScheduleDelayMs * kTimeMultiplier * 50ms,
      "Perform server span reporting the injected error"));
}

// Cross-boundary over shared memory: both request types carried by the exchange must propagate the
// trace to the tserver. Each inbound server span on TabletServer should be a child of the ysql
// outbound client span.
TEST_F(DistTraceTest, TestSharedMemorySpansReachTabletServer) {
  static constexpr auto kTableName = "shmem_crossing_test";
  ASSERT_OK(CreateTable(kTableName, 5));

  auto tp = GenerateTraceparent();
  ASSERT_OK(conn_->ExecuteFormat(
      "SET yb_dist_tracecontext = 'traceparent=''$0'''", tp.full));
  ASSERT_OK(conn_->FetchFormat("SELECT * FROM $0", kTableName));

  auto perform_span = ASSERT_RESULT(collector_.WaitForRemoteChildSpan(
      tp.trace_id, kSharedMemoryPerformSpanName,
      "ysql" /* client_service */, "TabletServer" /* server_service */));

  ASSERT_EQ(perform_span.str_attrs["rpc.system"], "yb_shmem");

  ASSERT_OK(collector_.WaitForRemoteChildSpan(
      tp.trace_id, kSharedMemoryObjectLockSpanName,
      "ysql" /* client_service */, "TabletServer" /* server_service */));

  // AcquireObjectLock's oids are trace-tagged; the SELECT takes ACCESS SHARE on the table.
  auto lock_span = ASSERT_RESULT(WaitForSpanWithAttr(
      tp.trace_id, kSharedMemoryObjectLockSpanName, "req.lock_oid.relation_oid",
      ASSERT_RESULT(FetchTableOid(kTableName))));
  ASSERT_EQ(lock_span.str_attrs["req.lock_oid.database_oid"], std::to_string(db_oid_));
  ASSERT_EQ(lock_span.str_attrs["req.lock_type"], "ACCESS_SHARE_LOCK");
}

// A too-large request falls back to RPC: no shmem span, attributes land on the RPC span.
TEST_F(DistTraceTest, TestSharedMemoryFallbackToRpc) {
  static constexpr auto kTableName = "shmem_fallback_test";
  ASSERT_OK(CreateTable(kTableName, 1));

  // A value far larger than the exchange makes SharedExchange::Obtain fail.
  auto tp = GenerateTraceparent();
  ASSERT_OK(conn_->ExecuteFormat(
      "INSERT INTO $0 VALUES (100, repeat('x', 1048576)) /*traceparent='$1'*/",
      kTableName, tp.full));

  ASSERT_OK(collector_.WaitForRemoteChildSpan(
      tp.trace_id, "rpc yb.tserver.PgClientService.Perform",
      "ysql" /* client_service */, "TabletServer" /* server_service */));

  auto rpc_span = ASSERT_RESULT(WaitForSpanWithTableName(
      tp.trace_id, "rpc yb.tserver.PgClientService.Perform", kTableName));
  ASSERT_EQ(rpc_span.service_name, "ysql");

  for (const auto& span : collector_.FindSpansByNamePrefix(
           tp.trace_id, kSharedMemoryPerformSpanName)) {
    if (span.service_name == "ysql") {
      ASSERT_FALSE(collector_.FindSpansByParent(tp.trace_id, span.span_id).empty())
          << "Childless shared memory span left by the abandoned attempt";
      ASSERT_NE(span.status_code, otlp_trace::Status::STATUS_CODE_ERROR) << span.status_message;
    }
  }
}

// Cross-boundary to master: a DDL fans out from the tserver to the master. A master inbound RPC
// span should join the query's trace as a child of a tserver outbound span -- proving the trace
// propagated the full PG -> tserver -> master chain. Any master method suffices, so match on the
// "rpc " prefix and distinguish the boundary by service_name (TabletServer -> Master).
TEST_F(DistTraceTest, TestDdlRpcReachesMaster) {
  auto tp = GenerateTraceparent();
  ASSERT_OK(conn_->ExecuteFormat(
      "SET yb_dist_tracecontext = 'traceparent=''$0'''", tp.full));
  ASSERT_OK(conn_->Execute(
      "CREATE TABLE master_crossing_test (id int PRIMARY KEY, val text)"));

  ASSERT_OK(collector_.WaitForRemoteChildSpan(
      tp.trace_id, "rpc yb.master.",
      "TabletServer" /* client_service */, "Master" /* server_service */));
}

// Runs a CREATE TABLE under a known traceparent and asserts the trace contains an
// UpdateTransaction the tserver sent to the master from a tablet apply thread.
TEST_F(DistTraceTest, TestApplyTaskCarriesTraceContextToMaster) {
  auto tp = GenerateTraceparent();
  ASSERT_OK(conn_->ExecuteFormat(
      "SET yb_dist_tracecontext = 'traceparent=''$0'''", tp.full));
  ASSERT_OK(conn_->Execute(
      "CREATE TABLE apply_task_test (id int PRIMARY KEY, val text)"));

  ASSERT_OK(collector_.WaitForLocalHopToRemoteSpan(
      tp.trace_id, "rpc yb.tserver.TabletServerService.UpdateTransaction",
      "Master" /* downstream_service */));
}

TEST_F(DistTraceTxnHeartbeatTest, TestTxnHeartbeatsNotTraced) {
  static constexpr auto kTableName = "txn_heartbeat_test";
  ASSERT_OK(CreateTable(kTableName, 1));

  auto tp = GenerateTraceparent();
  ASSERT_OK(conn_->ExecuteFormat("SET yb_dist_tracecontext = 'traceparent=''$0'''", tp.full));

  ASSERT_OK(conn_->Execute("BEGIN"));
  ASSERT_OK(conn_->ExecuteFormat("INSERT INTO $0 VALUES (100, 'hb')", kTableName));
  ASSERT_OK(conn_->Fetch("SELECT pg_sleep(1)"));
  ASSERT_OK(conn_->Execute("ROLLBACK"));

  // The abort RPC ends after every heartbeat this transaction sent, so once its span has been
  // exported, leaked heartbeat spans would have arrived too.
  ASSERT_OK(WaitFor(
      [&]() -> Result<bool> {
        return collector_.HasSpanWithName(
            tp.trace_id, "rpc yb.tserver.TabletServerService.AbortTransaction");
      },
      kOtelBatchScheduleDelayMs * kTimeMultiplier * 50ms,
      "AbortTransaction RPC span to appear in trace"));
  SleepFor(kOtelBatchScheduleDelayMs * kTimeMultiplier * 2ms);

  auto update_txn_spans = collector_.FindSpansByName(
      tp.trace_id, "rpc yb.tserver.TabletServerService.UpdateTransaction");
  for (const auto& span : update_txn_spans) {
    auto chain = span.op_name;
    std::string root_query;
    for (auto parent_id = span.parent_span_id; !parent_id.empty();) {
      auto parent = collector_.FindSpanBySpanId(tp.trace_id, parent_id);
      if (!parent) {
        chain += Format(" <- (unexported $0)", parent_id);
        break;
      }
      if (!parent->query_text.empty()) {
        root_query = parent->query_text;
      }
      chain += parent->query_text.empty()
          ? Format(" <- $0", parent->op_name)
          : Format(" <- $0 ['$1']", parent->op_name, parent->query_text);
      parent_id = parent->parent_span_id;
    }
    LOG(INFO) << "UpdateTransaction span in trace: service=" << span.service_name
              << ", chain: " << chain;
    ASSERT_EQ(root_query, "ROLLBACK") << "UpdateTransaction outside ROLLBACK: " << chain;
  }
  // Allow ROLLBACK's one-shot status update (client + server span); more means leaked heartbeats.
  ASSERT_LE(update_txn_spans.size(), 2) << "heartbeat spans leaked, see chains above";
}

// Runs a CREATE INDEX under a known traceparent and asserts the trace contains the BACKFILL INDEX
// statement run by the internal PG connection the tserver opens for the backfill, parented under
// the tserver's BackfillIndex span.
TEST_F(DistTraceTest, TestBackfillBackendJoinsQueryTrace) {
  ASSERT_OK(CreateTable("backfill_trace_test", 10));

  auto tp = GenerateTraceparent();
  ASSERT_OK(conn_->ExecuteFormat(
      "SET yb_dist_tracecontext = 'traceparent=''$0'''", tp.full));
  ASSERT_OK(conn_->Execute("CREATE INDEX backfill_trace_test_idx ON backfill_trace_test (val)"));

  auto backend_span = ASSERT_RESULT(collector_.WaitForCrossServiceChildSpan(
      tp.trace_id, "TabletServer" /* parent_service */,
      "rpc yb.tserver.TabletServerAdminService.BackfillIndex" /* parent_op_prefix */,
      "ysql" /* child_service */, "BACKFILL INDEX " /* child_query_prefix */));

  ASSERT_EQ(backend_span.trace_id, tp.trace_id);
  ASSERT_EQ(backend_span.op_name, "query");

  // BackfillIndex is a plain-protobuf RPC; its stub drains req.tablet_id without lightweight types.
  const auto tablet_ids = ASSERT_RESULT(FetchTabletIds("backfill_trace_test"));
  ASSERT_OK(WaitForSpanWithAttr(
      tp.trace_id, "rpc yb.tserver.TabletServerAdminService.BackfillIndex", "req.tablet_id",
      [&tablet_ids](const std::string& tablet_id) {
        return std::find(tablet_ids.begin(), tablet_ids.end(), tablet_id) != tablet_ids.end();
      }));
}

// The tracer provider uses a parent-based sampler: a span under an unsampled (-00) remote
// parent is not recorded, while a span under a sampled parent or with no parent is.
TEST_F(DistTraceRpcTest, TestSpanUnderUnsampledParentIsDropped) {
  google::FlagSaver flag_saver;
  dist_trace::ScopedTestDistTrace endpoint_setter(collector_.Url());
  dist_trace::InitDistTrace("ysql" /* service_name */, "dist-trace-sampler-test");
  auto cleanup = ScopeExit([] {
    dist_trace::ShutdownDistTrace();
  });

  using opentelemetry::trace::SpanContext;
  using opentelemetry::trace::SpanId;
  using opentelemetry::trace::TraceFlags;
  using opentelemetry::trace::TraceId;
  auto start_under = [](const SpanContext& parent) {
    opentelemetry::trace::StartSpanOptions options;
    options.parent = parent;
    return dist_trace::GetDistTracer()->StartSpan("child", options);
  };
  std::array<uint8_t, TraceId::kSize> trace_id_bytes;
  trace_id_bytes.fill(0x11);
  std::array<uint8_t, SpanId::kSize> span_id_bytes;
  span_id_bytes.fill(0x11);
  auto make_parent = [&](uint8_t flags) {
    return SpanContext(
        TraceId(opentelemetry::nostd::span<const uint8_t, TraceId::kSize>(
            trace_id_bytes.data(), trace_id_bytes.size())),
        SpanId(opentelemetry::nostd::span<const uint8_t, SpanId::kSize>(
            span_id_bytes.data(), span_id_bytes.size())),
        TraceFlags(flags), /* is_remote */ true);
  };
  const auto sampled_parent = make_parent(TraceFlags::kIsSampled);
  const auto unsampled_parent = make_parent(0);

  auto dropped = start_under(unsampled_parent);
  ASSERT_FALSE(dropped->IsRecording());
  ASSERT_FALSE(dropped->GetContext().IsSampled());
  ASSERT_EQ(dropped->GetContext().trace_id(), sampled_parent.trace_id());

  auto recorded = start_under(sampled_parent);
  ASSERT_TRUE(recorded->IsRecording());
  ASSERT_TRUE(recorded->GetContext().IsSampled());

  auto root = dist_trace::GetDistTracer()->StartSpan("root");
  ASSERT_TRUE(root->IsRecording());
  ASSERT_TRUE(root->GetContext().IsSampled());
}

// Every global object-lock release is followed by a second one at the acquire deadline, in case an
// acquire retry landed late. That deadline release must not join and stretch the DDL's trace.
TEST_F(DistTraceTest, TestLostMessageLockReleaseNotTraced) {
  static constexpr auto kReleaseSpan = "rpc yb.master.MasterService.ReleaseObjectLocksGlobal";
  // The second release fires lock_timeout + pg_client_extra_timeout_ms after the acquire.
  static constexpr auto kLockTimeout = 3s * kTimeMultiplier;
  static constexpr auto kPgClientExtraTimeout = kPgClientExtraTimeoutMs * 1ms;
  static constexpr auto kAcquireDeadline = kLockTimeout + kPgClientExtraTimeout;

  // First catalog access on a fresh connection preloads the relcache; keep that out of the timing.
  ASSERT_OK(conn_->Fetch("SELECT 1 FROM pg_class LIMIT 1"));

  auto tp = GenerateTraceparent();
  ASSERT_OK(conn_->ExecuteFormat("SET lock_timeout = '$0s'", kLockTimeout.count()));
  ASSERT_OK(conn_->ExecuteFormat("SET yb_dist_tracecontext = 'traceparent=''$0'''", tp.full));
  const auto ddl_start = std::chrono::steady_clock::now();
  ASSERT_OK(conn_->Execute("CREATE TABLE lost_release_test (id int PRIMARY KEY)"));

  // The detached release leaves no span, so count its arrivals on the master instead.
  auto master_releases = [this]() -> Result<int64_t> {
    int64_t result = 0;
    for (auto* master : cluster_->master_daemons()) {
      result += VERIFY_RESULT(master->GetMetric<int64>(
          &METRIC_ENTITY_server, "yb.master",
          &METRIC_handler_latency_yb_master_MasterDdl_ReleaseObjectLocksGlobal, "total_count"));
    }
    return result;
  };

  ASSERT_OK(collector_.VerifySpanCountInTrace(tp.trace_id, kReleaseSpan, 1));
  SleepFor(kOtelBatchScheduleDelayMs * kTimeMultiplier * 5ms);
  const auto releases_after_ddl = collector_.FindSpansByName(tp.trace_id, kReleaseSpan).size();
  const auto master_releases_after_ddl = ASSERT_RESULT(master_releases());
  // The acquire happened after ddl_start, so a baseline taken before the deadline cannot already
  // contain the deadline release.
  ASSERT_LT(std::chrono::steady_clock::now() - ddl_start, kAcquireDeadline)
      << "baseline taken after the acquire deadline, a leaked release would go unnoticed";

  SleepFor(kAcquireDeadline + kOtelBatchScheduleDelayMs * kTimeMultiplier * 10ms);
  ASSERT_GT(ASSERT_RESULT(master_releases()), master_releases_after_ddl)
      << "the deadline release never reached the master";
  ASSERT_EQ(collector_.FindSpansByName(tp.trace_id, kReleaseSpan).size(), releases_after_ddl)
      << "the deadline release joined the DDL trace";
}

TEST_F(DistTraceRpcTest, TestOtelInternalMessagesAreLogged) {
  google::FlagSaver flag_saver;
  dist_trace::ScopedTestDistTrace endpoint_setter(collector_.Url());
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_otel_internal_log_level) = "debug";

  static constexpr auto kError = "otel internal error";
  static constexpr auto kWarning = "otel internal warning";
  static constexpr auto kInfo = "otel internal info";
  static constexpr auto kDebug = "otel internal debug";

  RegexWaiterLogSink error_waiter(Format("E.*$0.*", kError));
  RegexWaiterLogSink warning_waiter(Format("W.*$0.*", kWarning));
  RegexWaiterLogSink info_waiter(Format("I.*$0.*", kInfo));
  RegexWaiterLogSink debug_waiter(Format("I.*$0.*", kDebug));

  dist_trace::InitDistTrace("ysql" /* service_name */, "dist-trace-otel-log-test");
  auto cleanup = ScopeExit([] {
    dist_trace::ShutdownDistTrace();
  });

  OTEL_INTERNAL_LOG_ERROR(kError);
  OTEL_INTERNAL_LOG_WARN(kWarning);
  OTEL_INTERNAL_LOG_INFO(kInfo);
  OTEL_INTERNAL_LOG_DEBUG(kDebug);

  ASSERT_OK(error_waiter.WaitFor(5s * kTimeMultiplier));
  ASSERT_OK(warning_waiter.WaitFor(5s * kTimeMultiplier));
  ASSERT_OK(info_waiter.WaitFor(5s * kTimeMultiplier));
  ASSERT_OK(debug_waiter.WaitFor(5s * kTimeMultiplier));
}

TEST_F(DistTraceRpcTest, TestOtelInternalLogLevelDefaultsToInfo) {
  google::FlagSaver flag_saver;
  dist_trace::ScopedTestDistTrace endpoint_setter(collector_.Url());

  static constexpr auto kError = "otel default internal error";
  static constexpr auto kInfo = "otel default internal info";
  static constexpr auto kDebug = "otel default internal debug";

  RegexWaiterLogSink error_waiter(Format("E.*$0.*", kError));
  RegexWaiterLogSink info_waiter(Format("I.*$0.*", kInfo));
  RegexWaiterLogSink debug_waiter(Format("I.*$0.*", kDebug));

  dist_trace::InitDistTrace("ysql" /* service_name */, "dist-trace-otel-default-log-level-test");
  auto cleanup = ScopeExit([] {
    dist_trace::ShutdownDistTrace();
  });

  OTEL_INTERNAL_LOG_ERROR(kError);
  OTEL_INTERNAL_LOG_INFO(kInfo);
  OTEL_INTERNAL_LOG_DEBUG(kDebug);

  ASSERT_OK(error_waiter.WaitFor(5s * kTimeMultiplier));
  ASSERT_OK(info_waiter.WaitFor(5s * kTimeMultiplier));
  ASSERT_EQ(debug_waiter.GetEventCount(), 0);
}

TEST_F(DistTraceRpcTest, TestOtelInternalLogLevelGFlagControlsSdkFiltering) {
  google::FlagSaver flag_saver;
  dist_trace::ScopedTestDistTrace endpoint_setter(collector_.Url());
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_otel_internal_log_level) = "error";

  static constexpr auto kError = "otel error threshold internal error";
  static constexpr auto kWarning = "otel error threshold internal warning";
  static constexpr auto kInfo = "otel error threshold internal info";
  static constexpr auto kDebug = "otel error threshold internal debug";

  RegexWaiterLogSink error_waiter(Format("E.*$0.*", kError));
  RegexWaiterLogSink warning_waiter(Format("W.*$0.*", kWarning));
  RegexWaiterLogSink info_waiter(Format("I.*$0.*", kInfo));
  RegexWaiterLogSink debug_waiter(Format("I.*$0.*", kDebug));

  dist_trace::InitDistTrace("ysql" /* service_name */, "dist-trace-otel-error-log-level-test");
  auto cleanup = ScopeExit([] {
    dist_trace::ShutdownDistTrace();
  });

  OTEL_INTERNAL_LOG_ERROR(kError);
  OTEL_INTERNAL_LOG_WARN(kWarning);
  OTEL_INTERNAL_LOG_INFO(kInfo);
  OTEL_INTERNAL_LOG_DEBUG(kDebug);

  ASSERT_OK(error_waiter.WaitFor(5s * kTimeMultiplier));
  ASSERT_EQ(warning_waiter.GetEventCount(), 0);
  ASSERT_EQ(info_waiter.GetEventCount(), 0);
  ASSERT_EQ(debug_waiter.GetEventCount(), 0);
}

TEST_F(DistTraceRpcTest, TestOtelInternalLogLevelNoneSuppressesAllMessages) {
  google::FlagSaver flag_saver;
  dist_trace::ScopedTestDistTrace endpoint_setter(collector_.Url());
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_otel_internal_log_level) = "none";

  static constexpr auto kError = "otel none threshold internal error";
  static constexpr auto kWarning = "otel none threshold internal warning";
  static constexpr auto kInfo = "otel none threshold internal info";
  static constexpr auto kDebug = "otel none threshold internal debug";

  RegexWaiterLogSink error_waiter(Format("E.*$0.*", kError));
  RegexWaiterLogSink warning_waiter(Format("W.*$0.*", kWarning));
  RegexWaiterLogSink info_waiter(Format("I.*$0.*", kInfo));
  RegexWaiterLogSink debug_waiter(Format("I.*$0.*", kDebug));

  dist_trace::InitDistTrace("ysql" /* service_name */, "dist-trace-otel-none-log-level-test");
  auto cleanup = ScopeExit([] {
    dist_trace::ShutdownDistTrace();
  });

  OTEL_INTERNAL_LOG_ERROR(kError);
  OTEL_INTERNAL_LOG_WARN(kWarning);
  OTEL_INTERNAL_LOG_INFO(kInfo);
  OTEL_INTERNAL_LOG_DEBUG(kDebug);

  ASSERT_EQ(error_waiter.GetEventCount(), 0);
  ASSERT_EQ(warning_waiter.GetEventCount(), 0);
  ASSERT_EQ(info_waiter.GetEventCount(), 0);
  ASSERT_EQ(debug_waiter.GetEventCount(), 0);
}

// Each kind of dropped-span or export-failure message logs at most once per
// ysql_yb_otel_log_throttle_interval_secs, with a suppressed count. Messages that differ only in
// per-call detail share a window, and different failures get their own. Other SDK messages are not
// throttled.
TEST_F(DistTraceRpcTest, TestOtelLogThrottle) {
  google::FlagSaver flag_saver;
  dist_trace::ScopedTestDistTrace endpoint_setter(collector_.Url());

  struct ThrottledKind {
    std::string regex;
    // Each message of a kind is the same failure with different per-call detail.
    std::vector<std::string> messages;
  };
  const std::vector<ThrottledKind> kinds = {
      {"W.*queue is full - dropping span.*",
       {"BatchSpanProcessor queue is full - dropping span."}},
      {"E.*Session state: connection failed.*",
       {"[OTLP HTTP Client] Session state: connection failed.Failed to connect after 0 ms",
        "[OTLP HTTP Client] Session state: connection failed.Failed to connect after 1 ms"}},
      {"E.*Session state: SSL handshake failed.*",
       {"[OTLP HTTP Client] Session state: SSL handshake failed.certificate expired"}},
      {"E.*Export failed, Status:500.*",
       {"[OTLP HTTP Client] Export failed, Status:500, Header:\tdate: 1,Body:",
        "[OTLP HTTP Client] Export failed, Status:500, Header:\tdate: 2,Body:"}},
      {"E.*Export failed, Status:400.*",
       {"[OTLP HTTP Client] Export failed, Status:400, Header:\tdate: 1,Body:"}},
      {"E.*ERROR: Export .* trace span\\(s\\) error: 1.*",
       {"[OTLP TRACE HTTP Exporter] ERROR: Export 5 trace span(s) error: 1",
        "[OTLP TRACE HTTP Exporter] ERROR: Export 7 trace span(s) error: 1"}},
      {"E.*ERROR: Export .* trace span\\(s\\) error: 2.*",
       {"[OTLP TRACE HTTP Exporter] ERROR: Export 5 trace span(s) error: 2"}},
  };
  static constexpr auto kOtherWarning = "otel unthrottled internal warning";
  static constexpr auto kOtherError = "otel unthrottled internal error";
  static constexpr int kCount = 100;

  std::vector<std::unique_ptr<RegexWaiterLogSink>> kind_waiters;
  std::vector<std::unique_ptr<RegexWaiterLogSink>> suppressed_waiters;
  for (const auto& kind : kinds) {
    kind_waiters.push_back(std::make_unique<RegexWaiterLogSink>(kind.regex));
    suppressed_waiters.push_back(std::make_unique<RegexWaiterLogSink>(Format(
        "$0\\[suppressed $1 similar messages\\].*", kind.regex,
        kCount * kind.messages.size())));
  }
  RegexWaiterLogSink other_warning_waiter(Format("W.*$0.*", kOtherWarning));
  RegexWaiterLogSink other_error_waiter(Format("E.*$0.*", kOtherError));

  dist_trace::InitDistTrace("ysql" /* service_name */, "dist-trace-otel-log-throttle-test");
  auto cleanup = ScopeExit([] {
    dist_trace::ShutdownDistTrace();
  });

  // The SDK logs the dropped-span message as a warning and the export failures as errors.
  auto log_sdk_message = [](const std::string& message) {
    if (message.starts_with("BatchSpanProcessor")) {
      OTEL_INTERNAL_LOG_WARN(message);
    } else {
      OTEL_INTERNAL_LOG_ERROR(message);
    }
  };
  auto log_throttled = [&] {
    for (const auto& kind : kinds) {
      for (const auto& message : kind.messages) {
        log_sdk_message(message);
      }
    }
  };
  auto assert_counts = [&](int logged, int suppressed) {
    for (size_t i = 0; i < kinds.size(); ++i) {
      SCOPED_TRACE(kinds[i].regex);
      ASSERT_EQ(kind_waiters[i]->GetEventCount(), logged);
      ASSERT_EQ(suppressed_waiters[i]->GetEventCount(), suppressed);
    }
  };

  // Logging at interval 0 starts every window now. A kind with two messages logs both.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_yb_otel_log_throttle_interval_secs) = 0;
  log_throttled();
  for (size_t i = 0; i < kinds.size(); ++i) {
    ASSERT_EQ(kind_waiters[i]->GetEventCount(), std::ssize(kinds[i].messages));
  }

  ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_yb_otel_log_throttle_interval_secs) = 3600;
  for (size_t i = 0; i < kinds.size(); ++i) {
    kind_waiters[i] = std::make_unique<RegexWaiterLogSink>(kinds[i].regex);
  }
  for (int i = 0; i < kCount; ++i) {
    log_throttled();
    OTEL_INTERNAL_LOG_WARN(kOtherWarning);
    OTEL_INTERNAL_LOG_ERROR(kOtherError);
  }
  ASSERT_EQ(other_warning_waiter.GetEventCount(), kCount);
  ASSERT_EQ(other_error_waiter.GetEventCount(), kCount);
  ASSERT_NO_FATALS(assert_counts(0 /* logged */, 0 /* suppressed */));

  // The next message of each kind reports what its own window suppressed.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_yb_otel_log_throttle_interval_secs) = 0;
  for (const auto& kind : kinds) {
    log_sdk_message(kind.messages.front());
  }
  ASSERT_NO_FATALS(assert_counts(1 /* logged */, 1 /* suppressed */));
}

TEST_F(DistTraceStalledCollectorTest, TestDroppedSpanLogIntervalChange) {
  TestIntervalChange("queue is full - dropping span");
}

TEST_F(DistTraceFailingCollectorTest, TestExportFailureLogIntervalChange) {
  TestIntervalChange("[OTLP TRACE HTTP Exporter] ERROR: Export");
}

TEST_F(DistTraceFailingCollectorTest, TestHttpClientFailureLogIntervalChange) {
  TestIntervalChange("[OTLP HTTP Client] Export failed, Status:503");
}

TEST_F(DistTraceFailingMasterCollectorTest, TestMasterExportFailureLogIntervalChange) {
  TestIntervalChange("[OTLP HTTP Client] Export failed, Status:503");
}

// A multi-row scan must emit exactly one executor-node span (not one per
// tuple), with the scan's storage RPC nested under it.
TEST_F(DistTraceRpcTest, TestNodeSpanPerNodeAndRpcNesting) {
  constexpr int kNumRows = 50;
  ASSERT_OK(CreateTable("node_span_test", kNumRows));

  auto tp = GenerateTraceparent();
  ASSERT_OK(conn_->ExecuteFormat(
      "SET yb_dist_tracecontext = 'traceparent=''$0'''", tp.full));

  ASSERT_OK(conn_->Fetch("SELECT * FROM node_span_test"));

  // At least one RPC span must be a direct child of the Seq Scan node span.
  ASSERT_OK(WaitFor(
      [&]() -> Result<bool> {
        auto scan_spans = collector_.FindSpansByNamePrefix(tp.trace_id, "Seq Scan");
        if (scan_spans.empty()) return false;
        auto rpc_spans = collector_.FindSpansByNamePrefix(tp.trace_id, "rpc ");
        return std::any_of(rpc_spans.begin(), rpc_spans.end(), [&](const Span& rpc) {
          return std::any_of(scan_spans.begin(), scan_spans.end(), [&](const Span& scan) {
            return rpc.parent_span_id == scan.span_id;
          });
        });
      },
      kOtelBatchScheduleDelayMs * kTimeMultiplier * 50ms,
      "Seq Scan node span with a child RPC span"));

  // Exactly one Seq Scan span regardless of row count; settle first so any
  // stray per-tuple spans would already have been exported.
  SleepFor(kOtelBatchScheduleDelayMs * kTimeMultiplier * 4ms);
  auto scan_spans = collector_.FindSpansByNamePrefix(tp.trace_id, "Seq Scan");
  ASSERT_EQ(scan_spans.size(), 1)
      << "expected exactly one Seq Scan node span, got " << scan_spans.size();

  // The node span starts within its parent execute span. Its end is not
  // asserted to be contained: node spans end at ExecEndNode (executor
  // teardown), which runs after the execute span has closed, so a small
  // overhang past the parent's end is expected.
  const auto& scan = scan_spans.front();
  auto parent = collector_.FindSpanBySpanId(tp.trace_id, scan.parent_span_id);
  ASSERT_TRUE(parent.has_value()) << "Seq Scan parent span not found";
  ASSERT_GE(scan.start_nanos, parent->start_nanos)
      << "Seq Scan starts before its parent '" << parent->op_name << "'";
}

// A cursor scanned across multiple FETCH messages must emit one Seq Scan node
// span per message. The node outlives each message (ExecEndNode only runs at
// CLOSE), so a single live span would attribute the second FETCH's work to
// the first message and leave the second FETCH's subtree empty.
TEST_F(DistTraceRpcTest, TestCursorFetchEmitsNodeSpanPerMessage) {
  constexpr int kNumRows = 50;
  ASSERT_OK(CreateTable("cursor_test", kNumRows));

  auto tp = GenerateTraceparent();
  ASSERT_OK(conn_->ExecuteFormat(
      "SET yb_dist_tracecontext = 'traceparent=''$0'''", tp.full));

  ASSERT_OK(conn_->Execute("BEGIN"));
  ASSERT_OK(conn_->Execute("DECLARE c CURSOR FOR SELECT * FROM cursor_test"));
  ASSERT_OK(conn_->Fetch("FETCH 5 FROM c"));
  ASSERT_OK(conn_->Fetch("FETCH 5 FROM c"));
  ASSERT_OK(conn_->Execute("CLOSE c"));
  ASSERT_OK(conn_->Execute("COMMIT"));

  ASSERT_OK(WaitFor(
      [&]() -> Result<bool> {
        return collector_.FindSpansByNamePrefix(tp.trace_id, "Seq Scan").size() >= 2;
      },
      kOtelBatchScheduleDelayMs * kTimeMultiplier * 50ms,
      "One Seq Scan node span per FETCH message"));

  // Settle so any stray span (e.g. one ended only at CLOSE) gets exported.
  SleepFor(kOtelBatchScheduleDelayMs * kTimeMultiplier * 4ms);
  auto scan_spans = collector_.FindSpansByNamePrefix(tp.trace_id, "Seq Scan");
  ASSERT_EQ(scan_spans.size(), 2)
      << "expected one Seq Scan node span per FETCH, got " << scan_spans.size();

  // Each FETCH's scan span must hang under its own message's spans, starting
  // within its parent.
  ASSERT_NE(scan_spans[0].parent_span_id, scan_spans[1].parent_span_id);
  for (const auto& scan : scan_spans) {
    auto parent = collector_.FindSpanBySpanId(tp.trace_id, scan.parent_span_id);
    ASSERT_TRUE(parent.has_value()) << "Seq Scan parent span not found";
    ASSERT_GE(scan.start_nanos, parent->start_nanos)
        << "Seq Scan starts before its parent '" << parent->op_name << "'";
  }
}

TEST_F(DistTraceRpcTest, TestErroredRpcSpanStatus) {
  google::FlagSaver flag_saver;
  dist_trace::ScopedTestDistTrace endpoint_setter(collector_.Url());
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_otel_batch_schedule_delay_ms) = kOtelBatchScheduleDelayMs;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_otel_batch_max_export_batch_size) =
      kOtelBatchMaxExportBatchSize;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_otel_batch_max_queue_size) = kOtelBatchMaxQueueSize;

  dist_trace::InitDistTrace("ysql" /* service_name */, "dist-trace-rpc-error-test");
  auto cleanup = ScopeExit([] {
    dist_trace::ShutdownDistTrace();
  });

  auto root_span = dist_trace::GetDistTracer()->StartSpan("rpc-error-test");
  {
    opentelemetry::trace::Scope scope(root_span);
    auto messenger = ASSERT_RESULT(rpc::MessengerBuilder("DistTraceRpcErrorTest").Build());
    auto shutdown_messenger = ScopeExit([&messenger] {
      messenger->Shutdown();
    });

    rpc::Proxy proxy(messenger.get(), cluster_->tablet_server(0)->bound_rpc_addr());
    static const rpc::RemoteMethod method("WrongServiceName", "ThisMethodDoesNotExist");
    google::protobuf::Empty req;
    google::protobuf::Empty resp;
    rpc::RpcController controller;
    const auto status = proxy.SyncRequest(&method, nullptr, req, &resp, &controller);
    ASSERT_TRUE(status.IsRemoteError()) << status;
  }
  root_span->End();

  ASSERT_OK(WaitFor(
      [&]() -> Result<bool> {
        return collector_.HasSpanWithNamePrefixAndStatusMessage(
            "rpc WrongServiceName.ThisMethodDoesNotExist",
            "Service WrongServiceName not registered on TabletServer");
      },
      kOtelBatchScheduleDelayMs * kTimeMultiplier * 50ms,
      "Errored RPC span to appear in trace"));
}

TEST_F(DistTraceRpcTimeoutTest, TestTimedOutRpcSpanStatus) {
  ASSERT_OK(CreateTable("rpc_timeout_test", 1));
  auto lock_conn = ASSERT_RESULT(Connect(true /* simple_query_protocol */));
  ASSERT_OK(lock_conn.Execute("BEGIN"));
  ASSERT_OK(lock_conn.Execute("UPDATE rpc_timeout_test SET val = 'locked' WHERE id = 1"));
  ASSERT_OK(conn_->Execute("SET yb_enable_pg_locks = true"));
  ASSERT_OK(conn_->Execute("SET yb_locks_min_txn_age = '0ms'"));

  ASSERT_OK(cluster_->SetFlagOnTServers(
      "TEST_delay_before_get_locks_status_ms", std::to_string(1000 * kTimeMultiplier)));

  auto tp = GenerateTraceparent();
  ASSERT_OK(conn_->ExecuteFormat(
      "SET yb_dist_tracecontext = 'traceparent=''$0'''", tp.full));

  ASSERT_NOK(conn_->Fetch(
      "SELECT * FROM pg_locks WHERE relation = 'rpc_timeout_test'::regclass"));

  ASSERT_OK(WaitFor(
      [&]() -> Result<bool> {
        auto rpc_spans = collector_.FindSpansByNamePrefix(tp.trace_id, "rpc ");
        return std::any_of(rpc_spans.begin(), rpc_spans.end(), [](const Span& span) {
          return span.op_name.starts_with("rpc yb.tserver.PgClientService.GetLockStatus") &&
                 span.status_message.find("timed out after") != std::string::npos;
        });
      },
      kOtelBatchScheduleDelayMs * kTimeMultiplier * 50ms,
      "Timed-out PgClientService.GetLockStatus RPC span to appear in trace"));
}

// Verifies every attribute on an RPC client span for a PgClientService.Perform call.
// Tests both a read (SELECT) and write (INSERT) path to ensure each attribute is populated.
TEST_F(DistTraceRpcTest, TestRpcSpanAttributes) {
  ASSERT_OK(CreateTable("rpc_attr_test", 5));

  // --- Read path: SELECT triggers PgClientService.Perform ---
  auto tp_read = GenerateTraceparent();
  ASSERT_OK(conn_->ExecuteFormat(
      "SET yb_dist_tracecontext = 'traceparent=''$0'''", tp_read.full));

  ASSERT_OK(conn_->Fetch("SELECT * FROM rpc_attr_test"));

  ASSERT_OK(WaitFor(
      [&]() -> Result<bool> {
        return collector_.FindRpcSpanWithTableName(tp_read.trace_id, "rpc_attr_test").has_value();
      },
      kOtelBatchScheduleDelayMs * kTimeMultiplier * 50ms,
      "RPC span with table name to appear for SELECT"));

  {
    auto span = collector_.FindRpcSpanWithTableName(tp_read.trace_id, "rpc_attr_test");
    ASSERT_TRUE(span) << "Expected at least one RPC span for SELECT";

    // --- rpc.table_names is stashed by PgSession via a thread-local and consumed by the
    //     OutboundCall constructor, so it lands on the RPC span (not on its parent pggate span).
    auto table_names_it = span->str_attrs.find("rpc.table_names");
    ASSERT_NE(table_names_it, span->str_attrs.end())
        << "rpc.table_names attribute missing on RPC span";
    ASSERT_FALSE(table_names_it->second.empty()) << "rpc.table_names should not be empty";
    ASSERT_STR_CONTAINS(table_names_it->second, "rpc_attr_test");
  }

  ASSERT_OK(conn_->Execute("RESET yb_dist_tracecontext"));

  // --- Write path: INSERT triggers PgClientService.Perform ---
  auto tp_write = GenerateTraceparent();
  ASSERT_OK(conn_->ExecuteFormat(
      "SET yb_dist_tracecontext = 'traceparent=''$0'''", tp_write.full));

  ASSERT_OK(conn_->Execute("INSERT INTO rpc_attr_test VALUES (100, 'traced_insert')"));

  ASSERT_OK(WaitFor(
      [&]() -> Result<bool> {
        return collector_.FindRpcSpanWithTableName(tp_write.trace_id, "rpc_attr_test").has_value();
      },
      kOtelBatchScheduleDelayMs * kTimeMultiplier * 50ms,
      "RPC span with table name to appear for INSERT"));

  {
    auto span = collector_.FindRpcSpanWithTableName(tp_write.trace_id, "rpc_attr_test");
    ASSERT_TRUE(span) << "Expected at least one RPC span for INSERT";

    // --- rpc.table_names lands on the RPC span itself (see the equivalent check in the
    //     SELECT branch above for the rationale).
    auto table_names_it = span->str_attrs.find("rpc.table_names");
    ASSERT_NE(table_names_it, span->str_attrs.end())
        << "rpc.table_names attribute missing on RPC span";
    ASSERT_FALSE(table_names_it->second.empty()) << "rpc.table_names should not be empty";
    ASSERT_STR_CONTAINS(table_names_it->second, "rpc_attr_test");
  }
}

// Regression test for the rpc.table_names publish path across a table rewrite.
TEST_F(DistTraceRpcTest, TestRpcSpanTableNamesAfterTruncate) {
  ASSERT_OK(CreateTable("rewrite_test", 5));

  // Pre-rewrite: relfilenode == pg_table_id, so the traced SELECT works and publishes the name.
  auto tp_before = GenerateTraceparent();
  ASSERT_OK(conn_->ExecuteFormat(
      "SET yb_dist_tracecontext = 'traceparent=''$0'''", tp_before.full));
  ASSERT_OK(conn_->Fetch("SELECT * FROM rewrite_test"));
  ASSERT_OK(WaitFor(
      [&]() -> Result<bool> {
        return collector_.FindRpcSpanWithTableName(tp_before.trace_id, "rewrite_test").has_value();
      },
      kOtelBatchScheduleDelayMs * kTimeMultiplier * 50ms,
      "RPC span with table name to appear for SELECT before TRUNCATE"));
  ASSERT_OK(conn_->Execute("RESET yb_dist_tracecontext"));

  // TRUNCATE rewrites the table, rotating its relfilenode away from the stable pg_table_id.
  ASSERT_OK(conn_->Execute("TRUNCATE rewrite_test"));

  // Post-rewrite traced SELECT: must NOT crash the backend, and must still publish the name.
  auto tp_after = GenerateTraceparent();
  ASSERT_OK(conn_->ExecuteFormat(
      "SET yb_dist_tracecontext = 'traceparent=''$0'''", tp_after.full));
  ASSERT_OK(conn_->Fetch("SELECT * FROM rewrite_test"));
  ASSERT_OK(WaitFor(
      [&]() -> Result<bool> {
        return collector_.FindRpcSpanWithTableName(tp_after.trace_id, "rewrite_test").has_value();
      },
      kOtelBatchScheduleDelayMs * kTimeMultiplier * 50ms,
      "RPC span with table name to appear for SELECT after TRUNCATE"));

  auto span = collector_.FindRpcSpanWithTableName(tp_after.trace_id, "rewrite_test");
  ASSERT_TRUE(span) << "Expected an RPC span carrying rpc.table_names after TRUNCATE";
  auto table_names_it = span->str_attrs.find("rpc.table_names");
  ASSERT_NE(table_names_it, span->str_attrs.end())
      << "rpc.table_names attribute missing on RPC span after TRUNCATE";
  ASSERT_STR_CONTAINS(table_names_it->second, "rewrite_test");

  // The connection must still be alive (backend did not crash).
  ASSERT_OK(conn_->Execute("RESET yb_dist_tracecontext"));
  // TODO (#30816): FetchRow<T> for non-string types fails on simple query protocol connections,
  // so fetch the count as text.
  ASSERT_EQ(
      ASSERT_RESULT(conn_->FetchRow<std::string>("SELECT count(*)::text FROM rewrite_test")), "0");
}

// Regression test for a backend crash on the first traced write after ADD PRIMARY KEY on a
// published table. The rewrite gives the table a new relfilenode while keeping its pg_table_id;
// a catcache invalidation of the old pg_class tuple then erased the tracing name mapping keyed
// by that shared pg_table_id, and the traced INSERT's flush failed to resolve the table name.
// The publication is required: it makes the old-relfilenode descriptor stay cached until after
// the rewritten table's descriptor (and mapping) is stored, so the erase hits the fresh entry.
TEST_F(DistTraceRpcTest, TestRpcSpanTableNamesAfterPkRewriteOnPublishedTable) {
  ASSERT_OK(CreateTable("pk_rewrite_test", 1));
  ASSERT_OK(conn_->Execute("CREATE PUBLICATION pk_rewrite_pub FOR ALL TABLES"));
  ASSERT_OK(conn_->Execute("ALTER TABLE pk_rewrite_test ADD PRIMARY KEY (id)"));

  auto tp = GenerateTraceparent();
  ASSERT_OK(conn_->ExecuteFormat(
      "SET yb_dist_tracecontext = 'traceparent=''$0'''", tp.full));

  // This INSERT used to abort the backend (NotFound in release builds).
  ASSERT_OK(conn_->Execute("INSERT INTO pk_rewrite_test VALUES (100, 'after_rewrite')"));

  ASSERT_OK(WaitFor(
      [&]() -> Result<bool> {
        return collector_.FindRpcSpanWithTableName(tp.trace_id, "pk_rewrite_test").has_value();
      },
      kOtelBatchScheduleDelayMs * kTimeMultiplier * 50ms,
      "RPC span with table name to appear for INSERT after ADD PRIMARY KEY"));

  auto span = collector_.FindRpcSpanWithTableName(tp.trace_id, "pk_rewrite_test");
  ASSERT_TRUE(span) << "Expected an RPC span carrying rpc.table_names after the PK rewrite";
  auto table_names_it = span->str_attrs.find("rpc.table_names");
  ASSERT_NE(table_names_it, span->str_attrs.end())
      << "rpc.table_names attribute missing on RPC span after the PK rewrite";
  ASSERT_STR_CONTAINS(table_names_it->second, "pk_rewrite_test");

  // The connection must still be alive (backend did not crash).
  ASSERT_OK(conn_->Execute("RESET yb_dist_tracecontext"));
  // TODO (#30816): FetchRow<T> for non-string types fails on simple query protocol connections,
  // so fetch the count as text.
  ASSERT_EQ(
      ASSERT_RESULT(conn_->FetchRow<std::string>(
          "SELECT count(*)::text FROM pk_rewrite_test")), "2");
}

// Catalog reads issued from PortalStart (ASH plan-id hashing on a cold cache) must sit under
// the execute span, not directly under the root query span.
TEST_F(DistTraceRpcTest, TestExecuteSpanCoversPortalStart) {
  ASSERT_OK(conn_->Execute(
      "CREATE TABLE customer (c_id int, c_d_id int, c_w_id int, c_first text, c_last text, "
      "c_balance numeric, PRIMARY KEY ((c_w_id, c_d_id) HASH, c_id))"));
  ASSERT_OK(conn_->Execute(
      "INSERT INTO customer SELECT i % 3000, (i / 3000) % 10, 1, 'first_'||i, 'last_'||i, 100.0 "
      "FROM generate_series(1, 30000) i"));

  // A fresh backend has cold catalog caches, so the lookups happen inside this query.
  auto fresh_conn = ASSERT_RESULT(Connect(true /* simple_query_protocol */));
  // The plan-id hash is only computed when plan tracking is on; pg19 defaults it to none.
  ASSERT_OK(fresh_conn.Execute("SET yb_pg_stat_plans_track = 'all'"));
  auto tp = GenerateTraceparent();
  ASSERT_OK(fresh_conn.FetchFormat(
      "SELECT c_first, c_last, c_balance FROM customer "
      "WHERE c_w_id = 1 AND c_d_id = 1 AND c_id = 42 /*traceparent='$0'*/", tp.full));

  // The root span ends last, so once it has arrived every child span is in the collector too.
  ASSERT_OK(collector_.VerifySpanCountInTrace(tp.trace_id, "query", 1));
  auto root = collector_.FindSpansByName(tp.trace_id, "query").front();
  auto execute_spans = collector_.FindSpansByName(tp.trace_id, "execute");
  ASSERT_EQ(execute_spans.size(), 1);

  size_t under_execute = 0;
  for (const auto& span : collector_.FindSpansByNamePrefix(tp.trace_id, "rpc ")) {
    if (span.service_name != "ysql") continue;
    ASSERT_NE(span.parent_span_id, root.span_id)
        << span.op_name << " is a direct child of the root query span";
    under_execute += span.parent_span_id == execute_spans.front().span_id;
  }
  ASSERT_GT(under_execute, 0) << "no RPC span parented to execute";
}

TEST_F(DistTraceConnMgrTest,
       YB_DISABLE_TEST_IN_SANITIZERS_OR_MAC(TraceparentStartupParamViaConnMgr)) {
  const auto tp = GenerateTraceparent();

  // Connection string with an explicit yb_dist_traceparent startup param; PGConnBuilder
  // no longer takes one (it propagates the active trace instead), so build it directly.
  auto conn_str = [&](uint16_t port) {
    return Format(
        "host=$0 port=$1 user=$2 yb_dist_traceparent='$3'",
        pg_ts->bind_host(), port, PGConnSettings::kDefaultUser, tp.full);
  };

  // Direct backend connection: the startup param populates yb_dist_tracecontext.
  auto direct_conn_str = conn_str(pg_ts->pgsql_rpc_port());
  auto direct_conn = ASSERT_RESULT(PGConn::Connect(
      direct_conn_str, false /* simple_query_protocol */, direct_conn_str));
  ASSERT_EQ(
      ASSERT_RESULT(direct_conn.FetchRow<std::string>("SHOW yb_dist_tracecontext")),
      Format("traceparent='$0'", tp.full));

  // Conn mgr replays the startup packet under auth passthrough; the param must be discarded.
  auto conn_mgr_conn_str = conn_str(pg_ts->ysql_port());
  auto conn_mgr_conn = ASSERT_RESULT(PGConn::Connect(
      conn_mgr_conn_str, false /* simple_query_protocol */, conn_mgr_conn_str));
  ASSERT_EQ(
      ASSERT_RESULT(conn_mgr_conn.FetchRow<std::string>("SHOW yb_dist_tracecontext")), "");
}

}  // namespace yb::pgwrapper
