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

#include "yb/tserver/xcluster_ddl_queue_handler.h"

#include <boost/algorithm/string.hpp>

#include <rapidjson/document.h>
#include <rapidjson/error/en.h>
#include <rapidjson/stringbuffer.h>
#include <rapidjson/writer.h>

#include "yb/cdc/xcluster_types.h"
#include "yb/client/client.h"
#include "yb/client/stateful_services/pg_auto_analyze_service_client.h"
#include "yb/common/constants.h"
#include "yb/common/hybrid_time.h"
#include "yb/common/json_util.h"
#include "yb/common/pg_types.h"
#include "yb/master/master_replication.pb.h"
#include "yb/tserver/tserver_xcluster_context_if.h"
#include "yb/tserver/xcluster_output_client.h"
#include "yb/util/scope_exit.h"
#include "yb/util/status_log.h"
#include "yb/util/sync_point.h"
#include "yb/yql/pgwrapper/libpq_utils.h"

DEFINE_RUNTIME_int32(xcluster_ddl_queue_max_retries_per_ddl, 5,
    "Maximum number of retries per DDL before we pause processing of the ddl_queue table.");

DEFINE_RUNTIME_uint32(xcluster_ddl_queue_statement_timeout_ms, 0,
    "Statement timeout to use for executing DDLs from the ddl_queue table. 0 means no timeout.");

// Random default value to avoid collisions.
DEFINE_RUNTIME_int64(xcluster_ddl_queue_advisory_lock_key, 8674896558949688690,
    "Advisory lock key to use for DDL queue handler sessions. This ensures only one handler "
    "processes the DDL queue at a time. A value of 0 means no advisory lock will be used.");

DEFINE_RUNTIME_bool(xcluster_ddl_queue_enable_transactional_ddl, true,
    "When enabled, multiple DDLs from the same source transaction are applied "
    "atomically within a transaction block on the target.");

DEFINE_RUNTIME_uint64(xcluster_ddl_queue_analyze_mutation_count, 1000000000000,
    "Mutation count reported to the auto analyze service for a table that was analyzed on the "
    "source. It has to exceed the target's analyze threshold, which grows with the size of "
    "the table (threshold = ysql_auto_analyze_threshold + ysql_auto_analyze_scale_factor * "
    "reltuples), so that the table is picked for an ANALYZE on the target. The default of 1e12 "
    "covers tables of up to ten trillion rows with the default scale factor of 0.1. Note that "
    "this does not bypass the auto analyze cooldown for the table.");

DEFINE_RUNTIME_uint32(xcluster_ddl_queue_terminate_backend_new_conn_timeout_ms, 5000,
    "Timeout for opening the Postgres connection used to terminate the backend running a "
    "replicated DDL.");

DEFINE_RUNTIME_uint32(xcluster_ddl_queue_terminate_backend_min_query_running_time_ms, 1000,
    "Only terminate the Postgres backend of a paused xCluster ddl_queue poller if its current "
    "query has been running for at least this long.");

DEFINE_test_flag(bool, xcluster_ddl_queue_handler_cache_connection, true,
    "Whether we should cache the ddl_queue handler's connection, or always recreate it.");

DEFINE_test_flag(bool, xcluster_ddl_queue_handler_log_queries, false,
    "Whether to log queries run by the XClusterDDLQueueHandler. "
    "Note that this could include sensitive information.");

DEFINE_test_flag(bool, xcluster_ddl_queue_handler_fail_at_end, false,
    "Whether the ddl_queue handler should fail at the end of processing (this will cause it "
    "to reprocess the current batch in a loop).");

DEFINE_test_flag(bool, xcluster_ddl_queue_handler_fail_at_start, false,
    "Whether the ddl_queue handler should fail at the start of processing (this will cause it "
    "to reprocess the current batch in a loop).");

DEFINE_test_flag(bool, xcluster_ddl_queue_handler_fail_before_incremental_safe_time_bump, false,
    "Whether the ddl_queue handler should skip updating the xCluster safe time per DDL.");

DEFINE_test_flag(bool, xcluster_ddl_queue_handler_fail_ddl, false,
    "Whether the ddl_queue handler should fail the ddl command that it executes.");

DEFINE_test_flag(string, xcluster_ddl_queue_handler_fail_ddl_matching, "",
    "If non-empty, the ddl_queue handler fails only the ddl commands whose query contains this "
    "substring.");

DECLARE_bool(disable_global_object_locks);
DECLARE_bool(enable_object_locking_for_table_locks);
DECLARE_bool(ysql_yb_enable_global_object_locking_infra);
DECLARE_bool(ysql_yb_ddl_transaction_block_enabled);
DECLARE_bool(ysql_yb_enable_advisory_locks);
DECLARE_bool(ysql_enable_auto_analyze);
DECLARE_bool(ysql_enable_auto_analyze_infra);
DECLARE_int32(ysql_node_level_mutation_reporting_timeout_ms);

#define VALIDATE_MEMBER(doc, member_name, expected_type) \
  SCHECK( \
      (doc).HasMember(member_name), NotFound, \
      Format("JSON parse error: '$0' member not found.", member_name)); \
  SCHECK( \
      (doc)[member_name].Is##expected_type(), InvalidArgument, \
      Format("JSON parse error: '$0' member should be of type $1.", member_name, #expected_type))

#define HAS_MEMBER_OF_TYPE(doc, member_name, is_type) \
  ((doc).HasMember(member_name) && (doc)[member_name].is_type())

namespace yb::tserver {

namespace {

const std::string kDDLQueueFullTableName =
    Format("$0.$1", xcluster::kDDLQueuePgSchemaName, xcluster::kDDLQueueTableName);
const std::string kReplicatedDDLsFullTableName =
    Format("$0.$1", xcluster::kDDLQueuePgSchemaName, xcluster::kDDLReplicatedTableName);
const std::string kLocalVariableDDLEndTime =
    Format("$0.$1", xcluster::kDDLQueuePgSchemaName, "ddl_queue_primary_key_ddl_end_time");
const std::string kLocalVariableQueryId =
    Format("$0.$1", xcluster::kDDLQueuePgSchemaName, "ddl_queue_primary_key_query_id");

const int kDDLQueueJsonVersion = 1;
const char* kDDLJsonCommandTag = "command_tag";
const char* kDDLJsonQuery = "query";
const char* kDDLJsonVersion = "version";
const char* kDDLJsonSchema = "schema";
const char* kDDLJsonUser = "user";
const char* kDDLJsonNewRelMap = "new_rel_map";
const char* kDDLJsonAnalyzeRels = "analyze_rels";
const char* kAnalyzeCommandTag = "ANALYZE";
const char* kDDLJsonRelName = "rel_name";
const char* kDDLJsonRelPgSchemaName = "rel_namespace";
const char* kDDLJsonRelFileOid = "relfile_oid";
const char* kDDLJsonColocationId = "colocation_id";
const char* kDDLJsonIsIndex = "is_index";
const char* kDDLJsonEnumLabelInfo = "enum_label_info";
const char* kDDLJsonTypeInfo = "type_info";
const char* kDDLJsonSequenceInfo = "sequence_info";
const char* kDDLJsonVariableMap = "variables";
const char* kDDLJsonManualReplication = "manual_replication";
const char* kDDLPrepStmtManualInsert = "manual_replication_insert";
const char* kDDLPrepStmtAlreadyProcessed = "already_processed_row";
const char* kDDLPrepStmtCommitTimesUpsert = "commit_times_insert";
const char* kDDLPrepStmtCommitTimesSelect = "commit_times_select";
const char* kDDLPrepStmtTargetRelfileNode = "target_relfilenode";
const int kDDLReplicatedTableSpecialKey = 1;
const char* kSafeTimeBatchCommitTimes = "commit_times";
const char* kSafeTimeBatchApplySafeTime = "apply_safe_time";
const char* kSafeTimeBatchLastCommitTimeProcessed = "last_commit_time_processed";

const std::unordered_set<std::string> kSupportedCommandTags {
    // Relations
    "CREATE TABLE",
    "CREATE TABLE AS",
    "SELECT INTO",
    "CREATE INDEX",
    "CREATE MATERIALIZED VIEW",
    "CREATE TYPE",
    "CREATE SEQUENCE",
    "DROP TABLE",
    "DROP INDEX",
    "DROP MATERIALIZED VIEW",
    "DROP TYPE",
    "DROP SEQUENCE",
    "ALTER TABLE",
    "ALTER INDEX",
    "ALTER TYPE",
    "ALTER SEQUENCE",
    "TRUNCATE TABLE",
    "REFRESH MATERIALIZED VIEW",
    "ANALYZE",
    // Pass thru DDLs
    "CREATE ACCESS METHOD",
    "CREATE AGGREGATE",
    "CREATE CAST",
    "CREATE COLLATION",
    "CREATE DOMAIN",
    "CREATE EXTENSION",
    "CREATE FOREIGN DATA WRAPPER",
    "CREATE FOREIGN TABLE",
    "CREATE FUNCTION",
    "CREATE OPERATOR",
    "CREATE OPERATOR CLASS",
    "CREATE OPERATOR FAMILY",
    "CREATE POLICY",
    "CREATE PROCEDURE",
    "CREATE ROUTINE",
    "CREATE RULE",
    "CREATE SCHEMA",
    "CREATE SERVER",
    "CREATE STATISTICS",
    "CREATE TEXT SEARCH CONFIGURATION",
    "CREATE TEXT SEARCH DICTIONARY",
    "CREATE TEXT SEARCH PARSER",
    "CREATE TEXT SEARCH TEMPLATE",
    "CREATE TRIGGER",
    "CREATE USER MAPPING",
    "CREATE VIEW",
    "COMMENT",
    "ALTER AGGREGATE",
    "ALTER CAST",
    "ALTER COLLATION",
    "ALTER DEFAULT PRIVILEGES",
    "ALTER DOMAIN",
    "ALTER FUNCTION",
    "ALTER MATERIALIZED VIEW",
    "ALTER OPERATOR",
    "ALTER OPERATOR CLASS",
    "ALTER OPERATOR FAMILY",
    "ALTER POLICY",
    "ALTER PROCEDURE",
    "ALTER ROUTINE",
    "ALTER RULE",
    "ALTER SCHEMA",
    "ALTER STATISTICS",
    "ALTER TEXT SEARCH CONFIGURATION",
    "ALTER TEXT SEARCH DICTIONARY",
    "ALTER TEXT SEARCH PARSER",
    "ALTER TEXT SEARCH TEMPLATE",
    "ALTER TRIGGER",
    "ALTER VIEW",
    "DROP ACCESS METHOD",
    "DROP AGGREGATE",
    "DROP CAST",
    "DROP COLLATION",
    "DROP DOMAIN",
    "DROP EXTENSION",
    "DROP FOREIGN DATA WRAPPER",
    "DROP FOREIGN TABLE",
    "DROP FUNCTION",
    "DROP OPERATOR",
    "DROP OPERATOR CLASS",
    "DROP OPERATOR FAMILY",
    "DROP OWNED",
    "DROP POLICY",
    "DROP PROCEDURE",
    "DROP ROUTINE",
    "DROP RULE",
    "DROP SCHEMA",
    "DROP SERVER",
    "DROP STATISTICS",
    "DROP TEXT SEARCH CONFIGURATION",
    "DROP TEXT SEARCH DICTIONARY",
    "DROP TEXT SEARCH PARSER",
    "DROP TEXT SEARCH TEMPLATE",
    "DROP TRIGGER",
    "DROP USER MAPPING",
    "DROP VIEW",
    "GRANT",
    "REVOKE",
    "IMPORT FOREIGN SCHEMA",
    "SECURITY LABEL",
};

bool IsAllowedGucVariable(const std::string& name) {
  static const std::unordered_set<std::string> kAllowedGucVariableNames = {
#define X(name) name,
#include "postgres/yb-extensions/yb_xcluster_ddl_replication/xcluster_ddl_replication_gucs.def"
#undef X
  };
  return kAllowedGucVariableNames.contains(boost::to_lower_copy(name));
}

Result<rapidjson::Document> ParseSerializedJson(const std::string& raw_json_data) {
  SCHECK(!raw_json_data.empty(), InvalidArgument, "Received empty json to parse.");

  // Serialized json string has an extra character at the front.
  const int64_t kCompleteJsonb = 1;
  SCHECK_EQ(raw_json_data[0], kCompleteJsonb, Corruption, "Could not parse serialized json.");

  rapidjson::Document doc;
  doc.Parse(raw_json_data.c_str() + 1);
  SCHECK(
      !doc.HasParseError(), Corruption,
      Format("Error parsing JSON: $0.", rapidjson::GetParseError_En(doc.GetParseError())));
  return doc;
}

// Parse the JSON string and return the XClusterDDLQueryInfo struct.
Result<XClusterDDLQueryInfo> GetDDLQueryInfo(
    const std::string& raw_json_data, int64 ddl_end_time, int64 query_id) {
  rapidjson::Document doc = VERIFY_RESULT(ParseSerializedJson(raw_json_data));
  XClusterDDLQueryInfo query_info;

  VALIDATE_MEMBER(doc, kDDLJsonVersion, Int);
  query_info.version = doc[kDDLJsonVersion].GetInt();
  SCHECK_EQ(query_info.version, kDDLQueueJsonVersion, InvalidArgument, "Invalid JSON version");

  query_info.ddl_end_time = ddl_end_time;
  query_info.query_id = query_id;

  VALIDATE_MEMBER(doc, kDDLJsonCommandTag, String);
  query_info.command_tag = doc[kDDLJsonCommandTag].GetString();
  VALIDATE_MEMBER(doc, kDDLJsonQuery, String);
  query_info.query = doc[kDDLJsonQuery].GetString();

  query_info.search_path_schema =
      HAS_MEMBER_OF_TYPE(doc, kDDLJsonSchema, IsString) ? doc[kDDLJsonSchema].GetString() : "";
  query_info.user =
      HAS_MEMBER_OF_TYPE(doc, kDDLJsonUser, IsString) ? doc[kDDLJsonUser].GetString() : "";

  query_info.is_manual_execution = HAS_MEMBER_OF_TYPE(doc, kDDLJsonManualReplication, IsBool);

  rapidjson::StringBuffer assignment_buffer;
  rapidjson::Writer<rapidjson::StringBuffer> writer(assignment_buffer);
  writer.StartObject();
  if (HAS_MEMBER_OF_TYPE(doc, kDDLJsonEnumLabelInfo, IsArray)) {
    writer.Key(kDDLJsonEnumLabelInfo);
    doc[kDDLJsonEnumLabelInfo].Accept(writer);
  }
  if (HAS_MEMBER_OF_TYPE(doc, kDDLJsonTypeInfo, IsArray)) {
    writer.Key(kDDLJsonTypeInfo);
    doc[kDDLJsonTypeInfo].Accept(writer);
  }
  if (HAS_MEMBER_OF_TYPE(doc, kDDLJsonSequenceInfo, IsArray)) {
    writer.Key(kDDLJsonSequenceInfo);
    doc[kDDLJsonSequenceInfo].Accept(writer);
  }
  writer.EndObject();
  query_info.json_for_oid_assignment = assignment_buffer.GetString();

  if (HAS_MEMBER_OF_TYPE(doc, kDDLJsonNewRelMap, IsArray)) {
    for (const auto& rel : doc[kDDLJsonNewRelMap].GetArray()) {
      VALIDATE_MEMBER(rel, kDDLJsonRelFileOid, Uint);
      VALIDATE_MEMBER(rel, kDDLJsonRelName, String);
      XClusterDDLQueryInfo::RelationInfo rel_info;
      rel_info.relfile_oid = rel[kDDLJsonRelFileOid].GetUint();
      rel_info.relation_name = rel[kDDLJsonRelName].GetString();
      if (rel.HasMember(kDDLJsonRelPgSchemaName)) {
        VALIDATE_MEMBER(rel, kDDLJsonRelPgSchemaName, String);
        rel_info.relation_pgschema_name = rel[kDDLJsonRelPgSchemaName].GetString();
      } else {
        rel_info.relation_pgschema_name = query_info.search_path_schema;
      }
      rel_info.is_index =
          HAS_MEMBER_OF_TYPE(rel, kDDLJsonIsIndex, IsBool) ? rel[kDDLJsonIsIndex].GetBool() : false;
      rel_info.colocation_id = HAS_MEMBER_OF_TYPE(rel, kDDLJsonColocationId, IsUint)
                                   ? rel[kDDLJsonColocationId].GetUint()
                                   : kColocationIdNotSet;

      query_info.relation_map.push_back(std::move(rel_info));
    }
  }
  if (HAS_MEMBER_OF_TYPE(doc, kDDLJsonAnalyzeRels, IsArray)) {
    for (const auto& rel : doc[kDDLJsonAnalyzeRels].GetArray()) {
      VALIDATE_MEMBER(rel, kDDLJsonRelName, String);
      VALIDATE_MEMBER(rel, kDDLJsonRelPgSchemaName, String);
      query_info.analyze_relations.push_back(
          {.relation_name = rel[kDDLJsonRelName].GetString(),
           .relation_pgschema_name = rel[kDDLJsonRelPgSchemaName].GetString()});
    }
  }
  if (HAS_MEMBER_OF_TYPE(doc, kDDLJsonVariableMap, IsObject)) {
    auto variables = doc[kDDLJsonVariableMap].GetObject();
    for (const auto& variable : variables) {
      auto name = variable.name.GetString();
      auto value = variable.value.GetString();
      query_info.variables[name] = value;
    }
  }

  return query_info;
}

// The safe time is only bumped past a commit time after its DDLs have run. History at or below the
// safe time may be compacted away, so reading ddl_queue there would fail with kSnapshotTooOld.
bool IsCommitTimeAlreadyProcessed(
    const HybridTime& commit_time, const HybridTime& published_safe_time) {
  return !published_safe_time.is_special() && commit_time <= published_safe_time;
}

}  // namespace

XClusterDDLQueueHandler::XClusterDDLQueueHandler(
    client::YBClient* local_client, const NamespaceName& namespace_name,
    const NamespaceId& source_namespace_id, const NamespaceId& target_namespace_id,
    const std::string& log_prefix, TserverXClusterContextIf& xcluster_context,
    ConnectToPostgresFunc connect_to_pg_func, UpdateSafeTimeFunc update_safe_time_func)
    : local_client_(local_client),
      namespace_name_(namespace_name),
      source_namespace_id_(source_namespace_id),
      target_namespace_id_(target_namespace_id),
      log_prefix_(log_prefix),
      xcluster_context_(xcluster_context),
      connect_to_pg_func_(std::move(connect_to_pg_func)),
      update_safe_time_func_(std::move(update_safe_time_func)) {}

XClusterDDLQueueHandler::~XClusterDDLQueueHandler() {}

bool XClusterDDLQueueHandler::HasDdlInFlight() const {
  return ddl_in_flight_.load(std::memory_order_acquire);
}

std::string XClusterDDLQueueHandler::GetRunningDdlDescription() const {
  std::lock_guard l(running_ddl_mutex_);
  return running_ddl_description_.empty() ? "none" : running_ddl_description_;
}

void XClusterDDLQueueHandler::KillPgConnection() {
  if (!ddl_in_flight_.load(std::memory_order_acquire)) {
    VLOG_WITH_PREFIX(1) << "KillPgConnection: no DDL in flight, nothing to terminate";
    return;
  }

  // Open a separate short-lived connection to issue the terminate.
  const auto deadline =
      CoarseMonoClock::Now() +
      MonoDelta::FromMilliseconds(FLAGS_xcluster_ddl_queue_terminate_backend_new_conn_timeout_ms);
  auto conn = connect_to_pg_func_(namespace_name_, deadline);
  if (!conn.ok()) {
    // Will retry on the consumer's next pass.
    YB_LOG_WITH_PREFIX_EVERY_N_SECS(WARNING, 30)
        << "Failed to connect to PostgreSQL to terminate the backend: " << conn.status();
    return;
  }

  // Read the flag and the pid together, after the connection is open.
  if (!ddl_in_flight_.load(std::memory_order_acquire)) {
    return;
  }
  auto pid = pg_backend_pid_.load(std::memory_order_acquire);
  if (pid == 0) {
    VLOG_WITH_PREFIX(1) << "KillPgConnection: no backend pid recorded, nothing to terminate";
    return;
  }

  auto terminated = pgwrapper::TryTerminateBackendWithRunningQuery(
      *conn, static_cast<int>(pid),
      FLAGS_xcluster_ddl_queue_terminate_backend_min_query_running_time_ms);
  if (!terminated.ok()) {
    // Will retry on the consumer's next pass.
    YB_LOG_WITH_PREFIX_EVERY_N_SECS(WARNING, 30)
        << "Failed to terminate PostgreSQL backend " << pid << ": " << terminated.status();
    return;
  }
  if (!*terminated) {
    VLOG_WITH_PREFIX(1) << "PostgreSQL backend " << pid
                        << " is not running a long query or has already exited";
    return;
  }

  LOG_WITH_PREFIX(INFO) << "Terminated PostgreSQL backend " << pid
                        << " to abort a replicated DDL, since replication has been paused";
  pg_backend_pid_.compare_exchange_strong(pid, 0);
}

void XClusterDDLQueueHandler::Shutdown() {
  ReleaseAdvisoryLock();
  pg_conn_.reset();
}

void XClusterDDLQueueHandler::ReleaseAdvisoryLock() {
  if (pg_conn_ && FLAGS_ysql_yb_enable_advisory_locks &&
      FLAGS_xcluster_ddl_queue_advisory_lock_key != 0) {
    // Optimistically unlock the advisory lock so we don't have to wait for the connection to close.
    // Use Fetch since pg_advisory_unlock_all() returns a (void) row.
    auto s = ResultToStatus(pg_conn_->Fetch("SELECT pg_catalog.pg_advisory_unlock_all()"));
    // Alright if we fail here, log an error and wait for the connection to close normally.
    WARN_NOT_OK(s, "Encountered error unlocking advisory lock for xCluster DDL queue handler");
  }
}

bool XClusterDDLQueueHandler::ShouldUseTransactionalDDL(
    const std::vector<XClusterDDLQueryInfo>& queries) const {
  return queries.size() > 1 &&
         FLAGS_xcluster_ddl_queue_enable_transactional_ddl &&
         FLAGS_ysql_yb_ddl_transaction_block_enabled &&
         // ysql_yb_ddl_transaction_block_enabled depends on global object locks
         FLAGS_enable_object_locking_for_table_locks && !FLAGS_disable_global_object_locks &&
         FLAGS_ysql_yb_enable_global_object_locking_infra;
}

Status XClusterDDLQueueHandler::ProcessQueriesForCommitTime(const HybridTime& commit_time) {
  auto queries = VERIFY_RESULT(GetQueriesToProcess(commit_time));

  std::vector<XClusterDDLQueryInfo> queries_to_process;
  for (auto& query_info : queries) {
    if (query_info.is_manual_execution) {
      RETURN_NOT_OK(ProcessManualExecutionQuery(query_info));
    } else {
      queries_to_process.push_back(std::move(query_info));
    }
  }

  if (queries_to_process.empty()) {
    return Status::OK();
  }

  const bool is_txn_batch = ShouldUseTransactionalDDL(queries_to_process);

  if (is_txn_batch) {
    VLOG_WITH_PREFIX(1) << "ExecuteCommittedDDLs: Starting transactional DDL batch with "
                        << queries_to_process.size() << " DDLs for commit time " << commit_time;
    RETURN_NOT_OK(RunAndLogQuery("BEGIN"));
  }

  // On failure, issue ABORT to return the postgres connection to idle, otherwise the next retry
  // would loop on the transaction being aborted. We drop the connection only if ABORT itself fails.
  bool txn_committed = !is_txn_batch;
  auto txn_cleanup = ScopeExit([this, &txn_committed]() {
    if (txn_committed) {
      return;
    }
    auto abort_status = RunAndLogQuery("ABORT");
    if (!abort_status.ok()) {
      LOG_WITH_PREFIX(WARNING)
          << "Failed to ABORT transactional DDL batch, dropping connection: " << abort_status;
      pg_conn_.reset();
      pg_backend_pid_.store(0, std::memory_order_release);
    }
  });

  for (const auto& query_info : queries_to_process) {
    VLOG_WITH_PREFIX(1) << "ExecuteCommittedDDLs: Processing entry " << query_info.ToString();
    SCHECK(
        kSupportedCommandTags.contains(query_info.command_tag), InvalidArgument,
        "Found unsupported command tag $0", query_info.command_tag);

    {
      std::lock_guard l(running_ddl_mutex_);
      running_ddl_description_ = Format(
          "$0 (ddl_end_time: $1, query_id: $2)", query_info.command_tag, query_info.ddl_end_time,
          query_info.query_id);
    }

    // Register source table mappings for new relations before running the DDL.
    // CREATE TABLE on the target needs the mapping to exist before it executes.
    std::unordered_set<YsqlFullTableName> new_relations;
    auto cleanup = ScopeExit([this, &new_relations]() {
      for (const auto& new_rel : new_relations) {
        xcluster_context_.ClearSourceTableInfoMappingForCreateTable(new_rel);
      }
      std::lock_guard l(running_ddl_mutex_);
      running_ddl_description_.clear();
    });
    RETURN_NOT_OK(ProcessNewRelations(query_info, new_relations, commit_time));

    auto s = query_info.command_tag == kAnalyzeCommandTag ? ProcessAnalyzeQuery(query_info)
                                                          : ProcessDDLQuery(query_info);
    if (!s.ok()) {
      RETURN_NOT_OK(ProcessFailedDDLQuery(s, query_info));
    }
    TEST_SYNC_POINT("XClusterDDLQueueHandler::DDLQueryProcessed");

    VLOG_WITH_PREFIX(2) << "ExecuteCommittedDDLs: "
                        << (is_txn_batch ? "Executed entry inside open transaction "
                                         : "Successfully processed entry ")
                        << query_info.ToString();
  }

  if (is_txn_batch) {
    RETURN_NOT_OK(RunAndLogQuery("COMMIT"));
    VLOG_WITH_PREFIX(1) << "ExecuteCommittedDDLs: Committed transactional DDL batch";
  }
  txn_committed = true;

  // Reset failure tracking only after the whole batch commits, so that the retry counter
  // accumulates across attempts when an earlier DDL keeps succeeding but a later one keeps failing.
  num_fails_for_this_ddl_ = 0;
  last_failed_query_.reset();
  original_failed_status_ = Status::OK();

  return Status::OK();
}

Status XClusterDDLQueueHandler::ExecuteCommittedDDLs() {
  SCHECK(safe_time_batch_, InternalError, "Safe time batch is not initialized");
  if (!safe_time_batch_->IsComplete()) {
    // Either:
    // 1. No new records to process, so return normally and let the poller update the safe time.
    // 2. We have new records to process, but no safe time.
    //    We need to wait until we get a safe apply time before processing this batch.
    return Status::OK();
  }

  // Marks this handler as processing the DDL batch, so that a pause can terminate the backend if
  // the batch cannot complete.
  ddl_in_flight_.store(true, std::memory_order_release);
  auto ddl_in_flight_clearer =
      ScopeExit([this] { ddl_in_flight_.store(false, std::memory_order_release); });

  TEST_SYNC_POINT("XClusterDDLQueueHandler::ExecuteCommittedDDLs");
  SCHECK(
      !FLAGS_TEST_xcluster_ddl_queue_handler_fail_at_start, InternalError,
      "Failing due to xcluster_ddl_queue_handler_fail_at_start");

  // Wait for all other pollers to have gotten to this safe time.
  const auto& apply_safe_time = safe_time_batch_->apply_safe_time;

  // TODO(#20928): Make these calls async.
  HybridTime safe_time_ht = VERIFY_RESULT(GetXClusterSafeTimeForNamespace());
  SCHECK(
      !safe_time_ht.is_special(), InternalError, "Found invalid safe time $0 for namespace $1",
      safe_time_ht, target_namespace_id_);
  SCHECK_GE(
      safe_time_ht, apply_safe_time, TryAgain,
      "Waiting for other pollers to catch up to safe time");

  const auto published_safe_time = VERIFY_RESULT(GetPublishedXClusterSafeTime());

  HybridTime last_commit_time_processed = safe_time_batch_->last_commit_time_processed;
  // For each commit time in order, we read the ddl_queue table and process the entries at that
  // time. This ensures that we process all of the DDLs in commit order. We use the ddl_end_time to
  // break ties in the case of multiple DDLs in a single transaction.
  for (const auto& commit_time : safe_time_batch_->commit_times) {
    if (commit_time > apply_safe_time) {
      // Ignore commit times that are greater than the apply safe time. These remaining commit times
      // will be moved to the next batch.
      break;
    }

    if (IsCommitTimeAlreadyProcessed(commit_time, published_safe_time)) {
      VLOG_WITH_PREFIX(1) << "ExecuteCommittedDDLs: Skipping commit time " << commit_time
                          << " which is at or below the published safe time "
                          << published_safe_time;
      last_commit_time_processed = commit_time;
      continue;
    }

    // TODO(#20928): Make these calls async.
    RETURN_NOT_OK(ProcessQueriesForCommitTime(commit_time));
    last_commit_time_processed = commit_time;

    SCHECK(
        !FLAGS_TEST_xcluster_ddl_queue_handler_fail_before_incremental_safe_time_bump,
        InternalError,
        "Failing due to xcluster_ddl_queue_handler_fail_before_incremental_safe_time_bump");

    // After running all the DDLs for this commit time, we can update the safe time to this point.
    // Note that this needs to be propagated out to master + tservers, so there is some delay. This
    // means that currently we can have some transient holes where DDLs are visible before they
    // should be.
    // Eg. Table rewrite, we create the new table and backfill the data, but the safe time is still
    // behind. Until the safe time gets updated, we would read the new table, but it would appear
    // empty.
    // Eg. Drop column, while safe time is still behind, we would be using the new schema (without
    // the column) for reads at a time that the column should still exist.
    //
    // TODO(#27071) Add extra fencing to ensure that we don't read the new schema until the safe
    // time is caught up.
    VLOG_WITH_PREFIX(1) << "ExecuteCommittedDDLs: Bumping safe time to " << commit_time;
    update_safe_time_func_(commit_time);
    auto bumped_commit_time = commit_time;
    TEST_SYNC_POINT_CALLBACK(
        "XClusterDDLQueueHandler::DdlQueueSafeTimeBumped", &bumped_commit_time);
  }

  SCHECK(
      !FLAGS_TEST_xcluster_ddl_queue_handler_fail_at_end, InternalError,
      "Failing due to xcluster_ddl_queue_handler_fail_at_end");

  // Update/Clear the cached and persisted times for the next batch.
  // If we fail at any point before this, the next poller will first reprocess this batch before
  // calling GetChanges.
  RETURN_NOT_OK(UpdateSafeTimeBatchAfterProcessing(last_commit_time_processed));

  return Status::OK();
}

Status XClusterDDLQueueHandler::ProcessNewRelations(
    const XClusterDDLQueryInfo& query_info, std::unordered_set<YsqlFullTableName>& new_relations,
    const HybridTime& commit_time) {
  const auto source_db_oid = VERIFY_RESULT(GetPgsqlDatabaseOid(source_namespace_id_));
  // If there are new relations, need to update the context with the table name -> source
  // table id mapping. This will be passed to CreateTable and will be used in
  // add_table_to_xcluster_target task to find the matching source table.
  for (const auto& rel : query_info.relation_map) {
    // Only need to set the backfill time for indexes.
    const auto& backfill_time_opt = rel.is_index ? commit_time : HybridTime::kInvalid;

    RETURN_NOT_OK(xcluster_context_.SetSourceTableInfoMappingForCreateTable(
        {namespace_name_, rel.relation_pgschema_name, rel.relation_name},
        PgObjectId(source_db_oid, rel.relfile_oid), rel.colocation_id, backfill_time_opt));
    new_relations.insert({namespace_name_, rel.relation_pgschema_name, rel.relation_name});
  }

  return Status::OK();
}

Status XClusterDDLQueueHandler::ProcessDDLQuery(const XClusterDDLQueryInfo& query_info) {
  std::stringstream setup_query;
  setup_query << "SET ROLE NONE;";

  // Pass information needed to assign OIDs that need to be preserved across the universes.
  setup_query << Format(
      "SELECT pg_catalog.yb_xcluster_set_next_oid_assignments($0);",
      pgwrapper::PqEscapeLiteral(query_info.json_for_oid_assignment));

  // Set session variables in order to pass the key to the replicated_ddls table.
  setup_query << Format("SET $0 TO $1;", kLocalVariableDDLEndTime, query_info.ddl_end_time);
  setup_query << Format("SET $0 TO $1;", kLocalVariableQueryId, query_info.query_id);

  // Set schema and role after setting the superuser extension variables.
  if (!query_info.search_path_schema.empty()) {
    setup_query << Format(
        "SET SCHEMA $0;", pgwrapper::PqEscapeLiteral(query_info.search_path_schema));
  }
  if (!query_info.user.empty()) {
    setup_query << Format("SET ROLE $0;", pgwrapper::PqEscapeIdentifier(query_info.user));
  }

  // Set needed session variables as on source.
  // Use set_config instead of SET to handle quoted strings.
  for (const auto& [name, value] : query_info.variables) {
    if (!IsAllowedGucVariable(name)) {
      LOG_WITH_PREFIX(WARNING) << "Ignoring unexpected variable in DDL queue entry: " << name;
      continue;
    }
    setup_query << Format(
        "SELECT pg_catalog.set_config($0, $1, false);", pgwrapper::PqEscapeLiteral(name),
        pgwrapper::PqEscapeLiteral(value));
  }

  const auto& fail_ddl_matching = FLAGS_TEST_xcluster_ddl_queue_handler_fail_ddl_matching;
  if (FLAGS_TEST_xcluster_ddl_queue_handler_fail_ddl ||
      (!fail_ddl_matching.empty() &&
       query_info.query.find(fail_ddl_matching) != std::string::npos)) {
    setup_query << "SET yb_test_fail_next_ddl TO 1;";
  }

  setup_query << Format(
      "SET statement_timeout TO $0;", FLAGS_xcluster_ddl_queue_statement_timeout_ms);

  RETURN_NOT_OK(RunAndLogQuery(setup_query.str()));
  RETURN_NOT_OK(RunAndLogQuery(query_info.query));
  RETURN_NOT_OK(
      // The SELECT here can't be last; otherwise, RunAndLogQuery complains that rows are returned.
      RunAndLogQuery(
          "SELECT pg_catalog.yb_xcluster_set_next_oid_assignments('{}');SET ROLE NONE;"
          "RESET search_path;"));
  return Status::OK();
}

Status XClusterDDLQueueHandler::ProcessFailedDDLQuery(
    const Status& s, const XClusterDDLQueryInfo& query_info) {
  DCHECK(!s.ok());

  LOG_WITH_PREFIX(WARNING) << "Error when running DDL: " << s
                           << (FLAGS_TEST_xcluster_ddl_queue_handler_log_queries
                                   ? Format(". Query: $0", query_info.ToString())
                                   : "");

  if (last_failed_query_ && last_failed_query_->MatchesQueryInfo(query_info)) {
    num_fails_for_this_ddl_++;
    if (num_fails_for_this_ddl_ >= FLAGS_xcluster_ddl_queue_max_retries_per_ddl) {
      LOG_WITH_PREFIX(WARNING) << "Failed to process DDL after " << num_fails_for_this_ddl_
                               << " retries. Pausing DDL replication.";
    }
  } else {
    last_failed_query_ = QueryIdentifier{query_info.ddl_end_time, query_info.query_id};
    num_fails_for_this_ddl_ = 1;
    original_failed_status_ = s;
  }

  if (IsDdlReplicationPausedDueToStuckDdl()) {
    return PausedStatus();
  }
  return s;
}

bool XClusterDDLQueueHandler::IsDdlReplicationPausedDueToStuckDdl() const {
  return num_fails_for_this_ddl_ >= FLAGS_xcluster_ddl_queue_max_retries_per_ddl;
}

Status XClusterDDLQueueHandler::PausedStatus() const {
  return original_failed_status_.CloneAndPrepend(Format(
      "DDL replication is paused due to repeated failures ($0 retries). Manual fix is "
      "required, followed by a leader stepdown of the target's ddl_queue tablet leader. ",
      num_fails_for_this_ddl_));
}

Status XClusterDDLQueueHandler::CheckForFailedQuery() {
  if (IsDdlReplicationPausedDueToStuckDdl()) {
    return PausedStatus();
  }
  return Status::OK();
}

Status XClusterDDLQueueHandler::ProcessManualExecutionQuery(
    const XClusterDDLQueryInfo& query_info) {
  return InsertIntoReplicatedDDLs(query_info, /* is_manual_execution */ true);
}

Result<std::optional<uint32_t>> XClusterDDLQueueHandler::GetTargetRelfileNodeOid(
    const XClusterDDLQueryInfo::AnalyzeRelationInfo& relation) {
  // The relation is identified by name because the target assigns its own relfilenode, which a
  // table rewrite on either side can change independently. A relation with no storage has no
  // DocDB table for the auto analyze service to track, so it is treated as missing.
  auto rows = VERIFY_RESULT(pg_conn_->FetchRows<pgwrapper::PGOid>(Format(
      "EXECUTE $0($1, $2)", kDDLPrepStmtTargetRelfileNode,
      pgwrapper::PqEscapeLiteral(relation.relation_pgschema_name),
      pgwrapper::PqEscapeLiteral(relation.relation_name))));
  if (rows.empty()) {
    return std::nullopt;
  }
  return rows.front();
}

Status XClusterDDLQueueHandler::ProcessAnalyzeQuery(const XClusterDDLQueryInfo& query_info) {
  // Reset the role in case an earlier query in this batch left one set; the queries below run
  // against the catalog and the extension's tables.
  RETURN_NOT_OK(RunAndLogQuery("SET ROLE NONE"));

  if (!FLAGS_ysql_enable_auto_analyze_infra) {
    YB_LOG_WITH_PREFIX_EVERY_N_SECS(WARNING, 300)
        << "ysql_enable_auto_analyze_infra is disabled, so the statistics of relations analyzed "
        << "on the xCluster source will remain stale on this universe. Dropped hint: "
        << query_info.query;
    return InsertIntoReplicatedDDLs(query_info, /* is_manual_execution */ false);
  }

  if (!FLAGS_ysql_enable_auto_analyze) {
    YB_LOG_WITH_PREFIX_EVERY_N_SECS(WARNING, 300)
        << "ysql_enable_auto_analyze is disabled, so the statistics of relations analyzed on the "
        << "xCluster source will remain stale on this universe until it is enabled. "
        << "Mutation counts will be accumulated (note that the count can be lost if the "
        << "service leader moves). Hint: " << query_info.query;
  }

  const auto db_oid = VERIFY_RESULT(GetPgsqlDatabaseOid(target_namespace_id_));

  stateful_service::IncreaseMutationCountersRequestPB req;
  for (const auto& relation : query_info.analyze_relations) {
    auto relfilenode_oid = VERIFY_RESULT(GetTargetRelfileNodeOid(relation));
    if (!relfilenode_oid) {
      // The relation has been dropped since the source analyzed it. Nothing to refresh.
      LOG_WITH_PREFIX(INFO) << "Skipping auto analyze hint for missing relation "
                            << relation.ToString();
      continue;
    }
    auto* table_mutation_count = req.add_table_mutation_counts();
    table_mutation_count->set_table_id(PgObjectId(db_oid, *relfilenode_oid).GetYbTableId());
    table_mutation_count->set_mutation_count(FLAGS_xcluster_ddl_queue_analyze_mutation_count);
  }

  // The mutation counter bump is best effort, a missed bump leaves the target with stale
  // statistics until the source analyzes again, which is far less severe than failing the entry
  // and eventually pausing DDL replication.
  if (req.table_mutation_counts_size() > 0) {
    if (!auto_analyze_client_) {
      auto_analyze_client_ = std::make_unique<client::PgAutoAnalyzeServiceClient>(*local_client_);
    }
    VLOG_WITH_PREFIX(2) << "Reporting mutation counts for auto analyze: " << req.ShortDebugString();
    auto status = ResultToStatus(auto_analyze_client_->IncreaseMutationCounters(
        req, MonoDelta::FromMilliseconds(FLAGS_ysql_node_level_mutation_reporting_timeout_ms)));
    if (!status.ok()) {
      LOG_WITH_PREFIX(WARNING)
          << "Failed to report mutation counts to the auto analyze service, the statistics of "
          << "the analyzed relations will remain stale on this universe until the source "
          << "analyzes them again: " << status << ". Request: " << req.ShortDebugString();
    }
  }

  // ANALYZE is not a DDL, so nothing fired the event trigger that would have recorded this entry.
  return InsertIntoReplicatedDDLs(query_info, /* is_manual_execution */ false);
}

Status XClusterDDLQueueHandler::InsertIntoReplicatedDDLs(
    const XClusterDDLQueryInfo& query_info, bool is_manual_execution) {
  rapidjson::Document doc;
  doc.SetObject();
  doc.AddMember(
      rapidjson::StringRef(kDDLJsonQuery),
      rapidjson::Value(query_info.query.c_str(), doc.GetAllocator()), doc.GetAllocator());
  if (is_manual_execution) {
    doc.AddMember(rapidjson::StringRef(kDDLJsonManualReplication), true, doc.GetAllocator());
  }

  RETURN_NOT_OK(RunAndLogQuery(Format(
      "EXECUTE $0($1, $2, $3)", kDDLPrepStmtManualInsert, query_info.ddl_end_time,
      query_info.query_id, pgwrapper::PqEscapeLiteral(common::WriteRapidJsonToString(doc)))));
  return Status::OK();
}

Status XClusterDDLQueueHandler::RunAndLogQuery(const std::string& query) {
  LOG_IF_WITH_PREFIX(INFO, FLAGS_TEST_xcluster_ddl_queue_handler_log_queries)
      << "XClusterDDLQueueHandler: Running query: " << query;
  return pg_conn_->Execute(query);
}

Result<bool> XClusterDDLQueueHandler::IsAlreadyProcessed(const XClusterDDLQueryInfo& query_info) {
  return pg_conn_->FetchRow<bool>(Format(
      "EXECUTE $0($1, $2)", kDDLPrepStmtAlreadyProcessed, query_info.ddl_end_time,
      query_info.query_id));
}

Status XClusterDDLQueueHandler::RunDdlQueueHandlerPrepareQueries(pgwrapper::PGConn* pg_conn) {
  std::stringstream query;
  // Read with tablet level consistency so that we see all the latest records.
  query << "SET yb_xcluster_consistency_level = tablet;";
  // Allow writes on target (read-only) cluster.
  query << "SET yb_non_ddl_txn_for_sys_tables_allowed = 1;";
  // Keep reading the catalog as of now even when yb_read_time is set (see GetRowsToProcess).
  query << "SET yb_read_time_skip_catalog = 1;";
  // Skip any data loads on the target since those records will be replicated (note that concurrent
  // index backfill uses a different flow). Skip sequence restart for TRUNCATE TABLE.
  query << "SET yb_xcluster_automatic_mode_target_ddl=true;";
  // Prepare replicated_ddls insert for manually replicated ddls.
  query << "PREPARE " << kDDLPrepStmtManualInsert << "(bigint, bigint, text) AS "
        << "INSERT INTO " << kReplicatedDDLsFullTableName << " VALUES ($1, $2, $3::jsonb);";
  // Prepare replicated_ddls select query.
  query << "PREPARE " << kDDLPrepStmtAlreadyProcessed << "(bigint, bigint) AS "
        << "SELECT EXISTS(SELECT 1 FROM " << kReplicatedDDLsFullTableName << " WHERE "
        << xcluster::kDDLQueueDDLEndTimeColumn << " = $1 AND " << xcluster::kDDLQueueQueryIdColumn
        << " = $2);";

  // Prepare commands for reading/upserting/deleting the special row in replicated_ddls.
  query << Format(
      "PREPARE $0 AS SELECT $1 FROM $2 WHERE $3 = $5 AND $4 = $5;", kDDLPrepStmtCommitTimesSelect,
      xcluster::kDDLQueueYbDataColumn, kReplicatedDDLsFullTableName,
      xcluster::kDDLQueueDDLEndTimeColumn, xcluster::kDDLQueueQueryIdColumn,
      kDDLReplicatedTableSpecialKey);
  query << Format(
      "PREPARE $0(text) AS INSERT INTO $1 VALUES ($2, $2, $$1::jsonb) "
      "ON CONFLICT ($3, $4) DO UPDATE SET $5 = EXCLUDED.$5;",  // Replace yb_data with new values.
      kDDLPrepStmtCommitTimesUpsert, kReplicatedDDLsFullTableName, kDDLReplicatedTableSpecialKey,
      xcluster::kDDLQueueDDLEndTimeColumn, xcluster::kDDLQueueQueryIdColumn,
      xcluster::kDDLQueueYbDataColumn);
  query << "PREPARE " << kDDLPrepStmtTargetRelfileNode << "(text, text) AS "
        << "SELECT c.relfilenode FROM pg_catalog.pg_class c "
        << "JOIN pg_catalog.pg_namespace n ON n.oid = c.relnamespace "
        << "WHERE n.nspname = $1 AND c.relname = $2 AND c.relfilenode != 0;";

  return pg_conn->Execute(query.str());
}

Status XClusterDDLQueueHandler::InitPGConnection() {
  if (!FLAGS_TEST_xcluster_ddl_queue_handler_cache_connection) {
    ReleaseAdvisoryLock();
    pg_conn_.reset();
    pg_backend_pid_.store(0, std::memory_order_release);
  }
  if (pg_conn_ && pg_conn_->ConnStatus() != CONNECTION_OK) {
    YB_LOG_WITH_PREFIX_EVERY_N_SECS(WARNING, 30)
        << "Dropping unhealthy PostgreSQL connection (status " << pg_conn_->ConnStatus()
        << "), will reconnect";
    pg_conn_.reset();
    pg_backend_pid_.store(0, std::memory_order_release);
  }
  if (pg_conn_) {
    return Status::OK();
  }

  // Create pg connection if it doesn't exist.
  CoarseTimePoint deadline = CoarseMonoClock::Now() + local_client_->default_rpc_timeout();
  auto pg_conn = std::make_unique<pgwrapper::PGConn>(
      VERIFY_RESULT(connect_to_pg_func_(namespace_name_, deadline)));

  if (FLAGS_ysql_yb_enable_advisory_locks && FLAGS_xcluster_ddl_queue_advisory_lock_key != 0) {
    // Acquire advisory lock to ensure only one handler processes the DDL queue at a time.
    // Use non-blocking try_advisory_lock to fail fast if another handler is already running.
    auto lock_acquired = VERIFY_RESULT(pg_conn->FetchRow<bool>(
        Format("SELECT pg_try_advisory_lock($0)", FLAGS_xcluster_ddl_queue_advisory_lock_key)));
    SCHECK(lock_acquired, IllegalState, "Failed to acquire advisory lock for DDL queue handler.");
    TEST_SYNC_POINT("XClusterDDLQueueHandler::AdvisoryLockAcquired");
  }

  RETURN_NOT_OK(RunDdlQueueHandlerPrepareQueries(pg_conn.get()));

  // Record the backend pid now, while the connection is idle. It cannot be fetched later from
  // another thread wanting to terminate a stuck DDL, since the connection will be busy by then.
  const auto backend_pid = static_cast<uint32_t>(pg_conn->BackendPID());

  pg_conn_ = std::move(pg_conn);
  pg_backend_pid_.store(backend_pid, std::memory_order_release);
  return Status::OK();
}

Result<HybridTime> XClusterDDLQueueHandler::GetXClusterSafeTimeForNamespace() {
  return local_client_->GetXClusterSafeTimeForNamespace(
      target_namespace_id_, master::XClusterSafeTimeFilter::DDL_QUEUE);
}

Result<HybridTime> XClusterDDLQueueHandler::GetPublishedXClusterSafeTime() {
  auto safe_time = xcluster_context_.GetSafeTime(target_namespace_id_);
  if (!safe_time.ok() && safe_time.status().IsTryAgain()) {
    return HybridTime::kInvalid;
  }
  return VERIFY_RESULT(std::move(safe_time)).value_or(HybridTime::kInvalid);
}

// Fetch all DDL entries from ddl_queue at the specified commit_time that have not yet been
// processed and inserted into replicated_ddls. Since replicated_ddls is updated when a DDL is
// executed on the target, and this query is read at commit_time, some rows may still appear
// even if they have already been processed. Therefore, IsAlreadyProcessed must be called
// for each row to ensure correctness.
Result<std::vector<std::tuple<int64, int64, std::string>>>
XClusterDDLQueueHandler::GetRowsToProcess(const HybridTime& commit_time) {
  // Since applies can come out of order, need to read at the apply_safe_time and not latest.
  // The catalog is read as of now instead (yb_read_time_skip_catalog).  Reading it as of the
  // commit time fails when the commit time is from before the restore created ddl_queue on the
  // target.  That is safe because the extension tables keep their definition and storage.
  // yb_disable_catalog_version_check is needed to SET yb_read_time in a multi-statement query
  // since that runs as a transaction block.  Skipping the check is fine because ddl_queue and
  // replicated_ddls keep their definition.
  RETURN_NOT_OK(pg_conn_->ExecuteFormat(
      "RESET search_path; SET ROLE NONE; SET yb_disable_catalog_version_check = 1; "
      "SET yb_read_time TO '$0 ht'",
      commit_time.ToUint64()));
  auto rows = VERIFY_RESULT((pg_conn_->FetchRows<int64_t, int64_t, std::string>(Format(
      "/*+ MergeJoin(q r) */ "
      "SELECT q.$0, q.$1, q.$2 FROM $3 AS q "
      "WHERE NOT EXISTS ("
      "  SELECT 1 "
      "  FROM $4 AS r "
      "  WHERE r.$0 = q.$0 AND r.$1 = q.$1 "
      ") "
      "ORDER BY q.$0 ASC;",
      xcluster::kDDLQueueDDLEndTimeColumn, xcluster::kDDLQueueQueryIdColumn,
      xcluster::kDDLQueueYbDataColumn, kDDLQueueFullTableName, kReplicatedDDLsFullTableName))));
  // DDLs are blocked when yb_read_time is non-zero, so reset.
  RETURN_NOT_OK(
      pg_conn_->Execute("SET yb_read_time = 0; SET yb_disable_catalog_version_check = 0"));

  VLOG_WITH_FUNC(2) << "Fetched '" << yb::AsString(rows) << "', apply_safe_time "
                    << commit_time.ToString();
  return rows;
}

Result<std::vector<XClusterDDLQueryInfo>> XClusterDDLQueueHandler::GetQueriesToProcess(
    const HybridTime& commit_time) {
  std::vector<XClusterDDLQueryInfo> query_infos;
  auto rows = VERIFY_RESULT(GetRowsToProcess(commit_time));
  for (const auto& [ddl_end_time, query_id, raw_json_data] : rows) {
    auto query_info = VERIFY_RESULT(GetDDLQueryInfo(raw_json_data, ddl_end_time, query_id));

    if (!VERIFY_RESULT(IsAlreadyProcessed(query_info))) {
      VLOG_WITH_FUNC(2) << "Query to be processed: " << query_info.ToString();
      query_infos.push_back(std::move(query_info));
    }
  }

  return query_infos;
}

Result<xcluster::SafeTimeBatch> XClusterDDLQueueHandler::FetchSafeTimeBatchFromReplicatedDdls(
    pgwrapper::PGConn* pg_conn) {
  auto rows = VERIFY_RESULT(
      pg_conn->FetchRows<std::string>(Format("EXECUTE $0", kDDLPrepStmtCommitTimesSelect)));
  SCHECK_LE(rows.size(), 1UL, InternalError, "Found more than one row in replicated_ddls");
  if (rows.empty()) {
    return xcluster::SafeTimeBatch();
  }
  const auto& row = rows.front();
  VLOG_WITH_FUNC(2) << "Fetched safe time batch row: " << row;
  auto doc = VERIFY_RESULT(ParseSerializedJson(row));

  xcluster::SafeTimeBatch safe_time_batch;

  auto convert_to_ht = [](uint64_t ht_int64, const char* field_name) -> Result<HybridTime> {
    HybridTime ht(ht_int64);
    SCHECK(
        !ht.is_special(), InternalError, "Found invalid $0: $1 in safe_time_batch", field_name, ht);
    return ht;
  };

  if (doc.HasMember(kSafeTimeBatchCommitTimes)) {
    VALIDATE_MEMBER(doc, kSafeTimeBatchCommitTimes, Array);
    for (const auto& commit_time : doc[kSafeTimeBatchCommitTimes].GetArray()) {
      safe_time_batch.commit_times.insert(
          VERIFY_RESULT(convert_to_ht(commit_time.GetUint64(), "commit_time")));
    }
  }

  auto get_ht_if_found = [&doc, &convert_to_ht](const char* field_name) -> Result<HybridTime> {
    if (!doc.HasMember(field_name)) {
      return HybridTime::kInvalid;
    }
    VALIDATE_MEMBER(doc, field_name, Int64);
    return convert_to_ht(doc[field_name].GetInt64(), field_name);
  };

  safe_time_batch.apply_safe_time = VERIFY_RESULT(get_ht_if_found(kSafeTimeBatchApplySafeTime));
  safe_time_batch.last_commit_time_processed =
      VERIFY_RESULT(get_ht_if_found(kSafeTimeBatchLastCommitTimeProcessed));

  return safe_time_batch;
}

Status XClusterDDLQueueHandler::ReloadSafeTimeBatchFromTableIfRequired() {
  if (safe_time_batch_) {
    return Status::OK();
  }
  safe_time_batch_ = VERIFY_RESULT(FetchSafeTimeBatchFromReplicatedDdls(pg_conn_.get()));
  return Status::OK();
}

Status XClusterDDLQueueHandler::PersistAndUpdateSafeTimeBatch(
    const std::set<HybridTime>& new_commit_times, const HybridTime& apply_safe_time) {
  if (new_commit_times.empty() && !apply_safe_time.is_valid()) {
    // We have nothing new to store or process so return.
    return Status::OK();
  }

  if (safe_time_batch_->commit_times.empty() && new_commit_times.empty()) {
    // We received an apply safe time, but no commit times to process, so can skip.
    return Status::OK();
  }

  SCHECK(safe_time_batch_, InternalError, "Safe time batch is not initialized");

  auto new_safe_time_batch = *safe_time_batch_;
  // Combine the new commit times with the existing commit times.
  new_safe_time_batch.commit_times.insert(new_commit_times.begin(), new_commit_times.end());
  new_safe_time_batch.apply_safe_time = apply_safe_time;
  return DoPersistAndUpdateSafeTimeBatch(std::move(new_safe_time_batch));
}

Status XClusterDDLQueueHandler::DoPersistAndUpdateSafeTimeBatch(
    xcluster::SafeTimeBatch new_safe_time_batch) {
  if (new_safe_time_batch == safe_time_batch_) {
    // Nothing to update.
    return Status::OK();
  }

  // Construct the json to insert into replicated_ddls.
  rapidjson::StringBuffer buffer;
  rapidjson::Writer<rapidjson::StringBuffer> writer(buffer);
  writer.StartObject();
  writer.Key(kSafeTimeBatchCommitTimes);
  writer.StartArray();
  for (const auto& commit_time : new_safe_time_batch.commit_times) {
    writer.Uint64(commit_time.ToUint64());
  }
  writer.EndArray();

  if (new_safe_time_batch.apply_safe_time.is_valid()) {
    writer.Key(kSafeTimeBatchApplySafeTime);
    writer.Int64(new_safe_time_batch.apply_safe_time.ToUint64());
  }
  if (new_safe_time_batch.last_commit_time_processed.is_valid()) {
    writer.Key(kSafeTimeBatchLastCommitTimeProcessed);
    writer.Int64(new_safe_time_batch.last_commit_time_processed.ToUint64());
  }
  writer.EndObject();

  const auto json_str = buffer.GetString();
  VLOG_WITH_PREFIX(2) << "Persisting safe time batch: " << json_str;

  RETURN_NOT_OK(ResetSafeTimeBatchOnFailure(pg_conn_->ExecuteFormat(
      "EXECUTE $0($1)", kDDLPrepStmtCommitTimesUpsert,
      pgwrapper::PqEscapeLiteral(json_str))));

  safe_time_batch_ = std::move(new_safe_time_batch);

  return Status::OK();
}

namespace {
Status VerifyCompleteSafeTimeBatch(
    const xcluster::SafeTimeBatch& safe_time_batch, const std::set<HybridTime>& new_commit_times,
    const HybridTime& apply_safe_time) {
  RSTATUS_DCHECK_EQ(
      safe_time_batch.apply_safe_time, apply_safe_time, InternalError,
      "Found different apply safe times for the same batch");
  // Also verify that new_commit_times is a subset of the commit times we have already have.
  for (const auto& commit_time : new_commit_times) {
    RSTATUS_DCHECK(
        safe_time_batch.commit_times.find(commit_time) != safe_time_batch.commit_times.end(),
        InternalError,
        Format(
            "Found commit time $0 that is not in the current batch $1", commit_time.ToString(),
            safe_time_batch.ToString()));
  }
  return Status::OK();
}
}  // namespace

Status XClusterDDLQueueHandler::UpdateSafeTimeBatchAfterProcessing(
    const HybridTime& last_commit_time_processed) {
  RSTATUS_DCHECK(safe_time_batch_, InternalError, "Safe time batch is uninitialized");

  auto new_safe_time_batch = *safe_time_batch_;
  new_safe_time_batch.apply_safe_time = HybridTime::kInvalid;
  new_safe_time_batch.last_commit_time_processed = last_commit_time_processed;

  // It's possible that we have commit times larger than the apply safe time, we only need to carry
  // those forward to the next batch.
  if (new_safe_time_batch.last_commit_time_processed.is_valid()) {
    std::erase_if(
        new_safe_time_batch.commit_times, [&new_safe_time_batch](const HybridTime& commit_time) {
          return commit_time <= new_safe_time_batch.last_commit_time_processed;
        });
  }

  // Update the commit times and clear the apply safe time.
  RETURN_NOT_OK(DoPersistAndUpdateSafeTimeBatch(std::move(new_safe_time_batch)));
  return Status::OK();
}

Status XClusterDDLQueueHandler::ResetSafeTimeBatchOnFailure(const Status& s) {
  // If we fail to run a query for the safe_time_batch, then we need to reset the cached values.
  if (!s.ok()) {
    safe_time_batch_.reset();
  }
  return s;
}

Status XClusterDDLQueueHandler::ProcessPendingBatchIfExists() {
  // We will check replicated_ddls (1,1) row if there is an existing full batch.
  // If we have a complete batch, we _must_ process it before calling GetChanges (since otherwise we
  //   could get a different apply_safe_time and lose DDLs).
  // If we have an incomplete batch, we will load it now, but skip processing it until we get a new
  //   apply_safe_time (from a future GetChanges call).
  RETURN_NOT_OK(CheckForFailedQuery());

  RETURN_NOT_OK(InitPGConnection());
  RETURN_NOT_OK(ReloadSafeTimeBatchFromTableIfRequired());
  return ExecuteCommittedDDLs();
}

Status XClusterDDLQueueHandler::ProcessGetChangesResponse(
    const XClusterOutputClientResponse& response) {
  DCHECK(response.status.ok());

  RETURN_NOT_OK(CheckForFailedQuery());
  RETURN_NOT_OK(InitPGConnection());

  // Load/update safe_time_batch_.
  RETURN_NOT_OK(ReloadSafeTimeBatchFromTableIfRequired());

  HybridTime apply_safe_time;
  if (response.get_changes_response->has_safe_hybrid_time()) {
    apply_safe_time = HybridTime(response.get_changes_response->safe_hybrid_time());
    SCHECK(
        !apply_safe_time.is_special(), InternalError,
        "Found invalid apply safe time $0 for namespace $1", apply_safe_time, target_namespace_id_);
  } else {
    apply_safe_time = HybridTime::kInvalid;
  }

  if (safe_time_batch_->IsComplete()) {
    // We failed to run this batch (eg xCluster safe time has not yet caught up), so we're
    // processing this batch again. Verify that it matches with the GetChanges response.
    RETURN_NOT_OK(VerifyCompleteSafeTimeBatch(
        *safe_time_batch_, response.ddl_queue_commit_times, apply_safe_time));
    // No need to update/persist any info in this case since it is the same.
  } else {
    // In the beginning/middle of processing a batch.
    RETURN_NOT_OK(PersistAndUpdateSafeTimeBatch(response.ddl_queue_commit_times, apply_safe_time));
  }

  // If the batch is complete then this will process all of its DDLs.
  return ExecuteCommittedDDLs();
}

Status XClusterDDLQueueHandler::UpdateSafeTimeForPause() {
  RETURN_NOT_OK(InitPGConnection());
  RETURN_NOT_OK(ReloadSafeTimeBatchFromTableIfRequired());

  auto max_commit_time = safe_time_batch_->last_commit_time_processed;
  const auto published_safe_time = VERIFY_RESULT(GetPublishedXClusterSafeTime());

  for (const auto& commit_time : safe_time_batch_->commit_times) {
    if (safe_time_batch_->apply_safe_time.is_valid() &&
        commit_time > safe_time_batch_->apply_safe_time) {
      // Ignore commit times that are greater than the apply safe time.
      break;
    }

    if (!IsCommitTimeAlreadyProcessed(commit_time, published_safe_time)) {
      auto queries = VERIFY_RESULT(GetQueriesToProcess(commit_time));
      if (!queries.empty()) {
        // Unprocessed DDL found.
        break;
      }
    }
    if (!max_commit_time.is_valid() || commit_time > max_commit_time) {
      max_commit_time = commit_time;
    }
  }

  if (!max_commit_time.is_valid()) {
    VLOG_WITH_PREFIX(1) << "UpdateSafeTimeForPause: No DDLs were ever processed.";
    return Status::OK();
  }

  // During a failover we first pause the replication and make sure a accurate xCluster safe time is
  // computed.
  // It is possible that in cases where there is no in-flight DDLs, the apply safe time that we set
  // in the past was higher than the last DDL commit time. This is safe since only the max time is
  // propagated and persisted on the safe time table. We just need to ensure this time is higher
  // than any executed DDL commit times, since DDLs cannot be rolled back in case of failovers.
  VLOG_WITH_PREFIX(1) << "UpdateSafeTimeForPause: Bumping safe time to " << max_commit_time;
  update_safe_time_func_(max_commit_time);
  return Status::OK();
}

}  // namespace yb::tserver
