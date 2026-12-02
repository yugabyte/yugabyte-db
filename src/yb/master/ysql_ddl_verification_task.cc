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
#include <sstream>

#include "yb/master/ysql_ddl_verification_task.h"

#include "yb/client/transaction_rpc.h"

#include "yb/dockv/reader_projection.h"

#include "yb/qlexpr/ql_expr.h"

#include "yb/common/colocated_util.h"
#include "yb/common/schema_pbutil.h"
#include "yb/common/wire_protocol.h"

#include "yb/master/catalog_manager.h"
#include "yb/master/master_defaults.h"
#include "yb/master/sys_catalog.h"

#include "yb/server/clock.h"

#include "yb/tablet/tablet.h"
#include "yb/tserver/tserver_service.pb.h"

#include "yb/util/flags.h"
#include "yb/util/logging.h"
#include "yb/util/monotime.h"
#include "yb/util/status_format.h"
#include "yb/util/status_log.h"

#include "yb/util/flags/flag_tags.h"

DEFINE_UNKNOWN_int32(ysql_transaction_bg_task_wait_ms, 200,
  "Amount of time the catalog manager background task thread waits "
  "between runs");

DEFINE_test_flag(bool, skip_transaction_verification, false,
    "Test only flag to keep the txn metadata in SysTablesEntryPB and skip"
    " transaction verification on the master");

DEFINE_test_flag(double, ysql_ddl_transaction_verification_failure_probability, 0,
    "Inject random failure in checking transaction status for DDL transactions");

DEFINE_test_flag(bool, ysql_ddl_fail_transaction_status_poll, false,
    "If true, fails the transaction status poll with an error instead of polling the transaction "
    "coordinator.");

DEFINE_test_flag(bool, yb_test_table_rewrite_keep_old_table, false,
    "Used together with the PG GUC yb_test_table_rewrite_keep_old_table in "
    "some unit tests where we want to test schema version mismatch error on "
    "concurrent DMLs. If the table is dropped too soon, we will just get a "
    "table does not exist error instead.");

DEFINE_RUNTIME_int32(ddl_requester_liveness_check_interval_secs, 10,
    "Interval in seconds between liveness checks for a background DDL operation's initiating "
    "transaction. If the transaction is detected as aborted, the background operation is stopped.");

using std::string;
using std::vector;

namespace yb {
namespace master {

static const char* kTableNameColName = "relname";
static const char* kTablegroupNameColName = "grpname";

namespace {

struct PgColumnFields {
  // Order determines the order in which the columns were created. This is equal to the
  // 'attnum' field in the pg_attribute table in PG catalog.
  int order;
  std::string attname;

  PgColumnFields(int attnum, std::string name) : order(attnum), attname(name) {}
};

string PrintPgCols(const vector<PgColumnFields>& pg_cols) {
  std::stringstream ss;
  ss << "{ ";
  for (const auto& col : pg_cols) {
    ss << "{" << col.attname << ", " << col.order << "} ";
  }
  ss << "}";
  return ss.str();
}

Status PgEntryExistsWithReadTime(
    SysCatalogTable* sys_catalog, const TableId& pg_table_id, PgOid entry_oid,
    std::optional<PgOid> relfilenode_oid, const ReadHybridTime& read_time, bool* result,
    HybridTime* read_restart_ht);

Status PgSchemaCheckerWithReadTime(SysCatalogTable* sys_catalog,
                                   const scoped_refptr<TableInfo>& table,
                                   const ReadHybridTime& read_time,
                                   std::optional<bool>* result,
                                   HybridTime* read_restart_ht);

bool MatchPgDocDBSchemaColumns(const scoped_refptr<TableInfo>& table,
                               const Schema& schema,
                               const vector<PgColumnFields>& pg_cols);

Result<vector<PgColumnFields>> ReadPgAttribute(SysCatalogTable* sys_catalog,
                                               scoped_refptr<TableInfo> table);

Status ReadPgAttributeWithReadTime(
    SysCatalogTable* sys_catalog,
    const scoped_refptr<TableInfo>& table,
    const ReadHybridTime& read_time,
    vector<PgColumnFields>* pg_cols,
    HybridTime* read_restart_ht);

Result<std::unique_ptr<docdb::YQLRowwiseIteratorIf>>
GetPgCatalogTableScanIterator(
  SysCatalogTable* sys_catalog,
  const PgTableReadData& read_data,
  PgOid oid_value,
  const dockv::ReaderProjection& projection,
  RequestScope* request_scope) {
  // Use Scan to query the given table, filtering by lookup_oid_col.
  auto iter = VERIFY_RESULT(read_data.NewUninitializedIterator(projection));

  PgsqlConditionPB cond;
  cond.add_operands()->set_column_id(projection.columns.front().id.rep());
  cond.set_op(QL_OP_EQUAL);
  cond.add_operands()->mutable_value()->set_uint32_value(oid_value);
  const dockv::KeyEntryValues empty_key_components;
  docdb::DocPgsqlScanSpec spec(
      read_data.schema(), rocksdb::kDefaultQueryId, nullptr, {}, empty_key_components,
      docdb::PgsqlConditionPBPtr(&cond), std::nullopt /* hash_code */,
      std::nullopt /* max_hash_code */);
  // Grab a RequestScope to prevent intent clean up, before we Init the iterator.
  *request_scope = VERIFY_RESULT(VERIFY_RESULT(sys_catalog->Tablet())->CreateRequestScope());
  RETURN_NOT_OK(iter->Init(spec));
  return iter;
}

// Postgres' catalog of online schema change jobs (pg_yb_online_schema_change.h).
constexpr PgOid kPgYbOnlineSchemaChangeTableOid = 8124;

// The status column of online schema change job pg_job_id's row in its database's
// pg_yb_online_schema_change, or nullopt if the job has no row.
Result<std::optional<std::string>> PgOnlineSchemaChangeJobStatus(
    SysCatalogTable* sys_catalog, PgOid database_oid, int64_t pg_job_id,
    const ReadHybridTime& read_time, HybridTime* read_restart_ht) {
  auto read_data = VERIFY_RESULT(sys_catalog->TableReadData(
      GetPgsqlTableId(database_oid, kPgYbOnlineSchemaChangeTableOid), read_time));
  const auto job_id_col = VERIFY_RESULT(read_data.ColumnByName("job_id")).rep();
  const auto status_col = VERIFY_RESULT(read_data.ColumnByName("status")).rep();
  dockv::ReaderProjection projection;
  projection.Init(read_data.schema(), {job_id_col, status_col});
  auto iter = VERIFY_RESULT(read_data.NewUninitializedIterator(projection));
  PgsqlConditionPB cond;
  cond.add_operands()->set_column_id(job_id_col);
  cond.set_op(QL_OP_EQUAL);
  cond.add_operands()->mutable_value()->set_int64_value(pg_job_id);
  const dockv::KeyEntryValues empty_key_components;
  docdb::DocPgsqlScanSpec spec(
      read_data.schema(), rocksdb::kDefaultQueryId, nullptr, {}, empty_key_components,
      docdb::PgsqlConditionPBPtr(&cond), std::nullopt /* hash_code */,
      std::nullopt /* max_hash_code */);
  RequestScope request_scope =
      VERIFY_RESULT(VERIFY_RESULT(sys_catalog->Tablet())->CreateRequestScope());
  RETURN_NOT_OK(iter->Init(spec));
  qlexpr::QLTableRow row;
  const bool found = VERIFY_RESULT(iter->FetchNext(&row));
  *read_restart_ht = VERIFY_RESULT(iter->GetReadRestartData()).restart_time;
  if (!found) {
    return std::nullopt;
  }
  return row.GetValue(status_col)->get().string_value();
}

// The outcome of the online schema change step whose transaction enrolled `pb`, a source table,
// without changing its schema (YsqlDdlTxnVerifierStatePB.contains_online_schema_change_op). No
// schema comparison can tell, and the transaction's status is gone once it has applied, so the
// job's row in pg_yb_online_schema_change, which the step writes, decides: a begin committed iff
// the row exists, and a finish or abort iff the row is no longer active.
Result<std::optional<bool>> OnlineSchemaChangeStepCommitted(
    SysCatalogTable* sys_catalog, const TableInfo& table, const SysTablesEntryPB& pb,
    const ReadHybridTime& read_time, HybridTime* read_restart_ht) {
  if (!pb.has_online_schema_change_job()) {
    return std::nullopt;
  }
  const auto& job = pb.online_schema_change_job();
  const auto status = VERIFY_RESULT(PgOnlineSchemaChangeJobStatus(
      sys_catalog, VERIFY_RESULT(GetPgsqlDatabaseOidByTableId(table.id())), job.pg_job_id(),
      read_time, read_restart_ht));
  if (job.state() == OnlineSchemaChangeJobPB::WAITING_FOR_BEGIN) {
    return status.has_value();
  }
  // A finish or abort, which releases the job's fence, committed iff the job is no longer active.
  if (!job.fence_release_transaction_id().empty() &&
      job.fence_release_transaction_id() == pb.transaction().transaction_id()) {
    return status.has_value() && *status != "active";
  }
  return std::nullopt;
}

Result<bool> PgEntryExists(SysCatalogTable& sys_catalog,
                           const TableId& pg_table_id,
                           PgOid entry_oid,
                           std::optional<PgOid> relfilenode_oid) {
  bool result = false;
  RETURN_NOT_OK(sys_catalog.ReadWithRestarts(std::bind(
      &PgEntryExistsWithReadTime, &sys_catalog, pg_table_id, entry_oid, relfilenode_oid,
      std::placeholders::_1, &result, std::placeholders::_2)));
  return result;
}

// Note: "relfilenode_oid" is only used for rewritten tables. For rewritten tables, we need to
// check both the oid and the relfilenode columns in pg_class.
Status PgEntryExistsWithReadTime(
    SysCatalogTable* sys_catalog, const TableId& pg_table_id, PgOid entry_oid,
    std::optional<PgOid> relfilenode_oid, const ReadHybridTime& read_time, bool* result,
    HybridTime* read_restart_ht) {
  auto read_data = VERIFY_RESULT(sys_catalog->TableReadData(pg_table_id, read_time));

  auto oid_col = VERIFY_RESULT(read_data.ColumnByName("oid")).rep();
  ColumnIdRep relfilenode_col = kInvalidColumnId.rep();

  dockv::ReaderProjection projection;

  bool is_rewritten_table = relfilenode_oid.has_value();
  if (is_rewritten_table) {
    relfilenode_col = VERIFY_RESULT(read_data.ColumnByName("relfilenode"));
    projection.Init(read_data.schema(), {oid_col, relfilenode_col});
  } else {
    projection.Init(read_data.schema(), {oid_col});
  }

  RequestScope request_scope;
  auto iter = VERIFY_RESULT(
      GetPgCatalogTableScanIterator(sys_catalog, read_data, entry_oid, projection, &request_scope));

  // If no rows found, the entry does not exist.
  qlexpr::QLTableRow row;
  if (!VERIFY_RESULT(iter->FetchNext(&row))) {
    *read_restart_ht = VERIFY_RESULT(iter->GetReadRestartData()).restart_time;
    *result = false;
    return Status::OK();
  }

  // The entry exists. Expect only one row.
  SCHECK(!VERIFY_RESULT(iter->FetchNext(nullptr)), Corruption, "Too many rows found");
  if (is_rewritten_table) {
    const auto& relfilenode = row.GetValue(relfilenode_col);
    if (relfilenode->get().uint32_value() != *relfilenode_oid) {
      *read_restart_ht = VERIFY_RESULT(iter->GetReadRestartData()).restart_time;
      *result = false;
      return Status::OK();
    }
  }
  *read_restart_ht = VERIFY_RESULT(iter->GetReadRestartData()).restart_time;
  *result = true;
  return Status::OK();
}

Result<std::optional<bool>> PgSchemaChecker(
    SysCatalogTable& sys_catalog, const scoped_refptr<TableInfo>& table) {
  std::optional<bool> result{std::nullopt};
  RETURN_NOT_OK(sys_catalog.ReadWithRestarts(
    std::bind(&PgSchemaCheckerWithReadTime, &sys_catalog, table, std::placeholders::_1, &result,
      std::placeholders::_2)));
  return result;
}

Status PgSchemaCheckerWithReadTime(SysCatalogTable* sys_catalog,
                                   const scoped_refptr<TableInfo>& table,
                                   const ReadHybridTime& read_time,
                                   std::optional<bool>* result,
                                   HybridTime* read_restart_ht) {
  PgOid oid = kPgInvalidOid;
  string pg_catalog_table_id, name_col;

  if (table->IsColocationParentTable()) {
    // The table we have is a dummy parent table, hence not present in YSQL.
    // We need to check a tablegroup instead.
    const auto tablegroup_id = GetTablegroupIdFromParentTableId(table->id());
    const PgOid database_oid = VERIFY_RESULT(GetPgsqlDatabaseOidByTablegroupId(tablegroup_id));
    oid = VERIFY_RESULT(GetPgsqlTablegroupOid(tablegroup_id));
    pg_catalog_table_id = GetPgsqlTableId(database_oid, kPgYbTablegroupTableOid);
    name_col = kTablegroupNameColName;
  } else {
    const PgOid database_oid = VERIFY_RESULT(GetPgsqlDatabaseOidByTableId(table->id()));
    pg_catalog_table_id = GetPgsqlTableId(database_oid, kPgClassTableOid);
    oid = VERIFY_RESULT(table->GetPgTableOid());
    name_col = kTableNameColName;
  }

  VLOG(3) << "Checking PG catalog for table " << table->ToString()
                    << " with id: " << table->id()
                    << " with oid " << oid
                    << " in pg_catalog table " << pg_catalog_table_id
                    << " at read time " << read_time;

  auto read_data = VERIFY_RESULT(sys_catalog->TableReadData(pg_catalog_table_id, read_time));
  auto oid_col_id = VERIFY_RESULT(read_data.ColumnByName("oid")).rep();
  auto relname_col_id = VERIFY_RESULT(read_data.ColumnByName(name_col)).rep();
  dockv::ReaderProjection projection;

  ColumnIdRep relfilenode_col_id = kInvalidColumnId.rep();
  // If this isn't a system table, we need to check if the relfilenode in pg_class matches the
  // DocDB table ID (as the table may have been rewritten).
  // For colocated parent table are never rewritten so we can skip them. Also, they do not exist in
  // YSQL so we cannot check its relfilenode.
  bool check_relfilenode = !table->is_system() && !table->IsColocationParentTable();
  if (check_relfilenode) {
    relfilenode_col_id = VERIFY_RESULT(read_data.ColumnByName("relfilenode")).rep();
    projection.Init(read_data.schema(),
        {oid_col_id, relname_col_id, relfilenode_col_id});
  } else {
    projection.Init(read_data.schema(), {oid_col_id, relname_col_id});
  }

  RequestScope request_scope;
  auto iter = VERIFY_RESULT(GetPgCatalogTableScanIterator(
      sys_catalog, read_data, oid, projection, &request_scope));

  auto l = table->LockForRead();
  if (!l->has_ysql_ddl_txn_verifier_state()) {
    if (!l->pb.has_transaction()) {
      // Both verifier state and transaction were cleared, consistent with an explicit
      // cleanup by a known master path like ClearYsqlTxnState
      LOG(INFO) << "Skipping DDL schema comparison for " << table->ToString()
                << " because ysql_ddl_txn_verifier_state and transaction were both cleared"
                << " (likely by a concurrent task)";
      *result = std::nullopt;
      return Status::OK();
    }
    return STATUS_FORMAT(Aborted, "Not performing transaction verification for table $0 as it no "
                         "longer has any transaction verification state", table->ToString());
  }

  qlexpr::QLTableRow row;
  bool table_found = false;
  bool table_rewritten = false;

  if (VERIFY_RESULT(iter->FetchNext(&row))) {
    // One row found in pg_class matching the oid. Perform the check on the relfilenode column, if
    // required (as in the case of table rewrite).
    table_found = true;
    if (check_relfilenode) {
      const auto& relfilenode_col = row.GetValue(relfilenode_col_id);
      const auto& docdb_relfilenodeOid = VERIFY_RESULT(table->GetPgRelfilenodeOid());
      if (relfilenode_col->get().uint32_value() != docdb_relfilenodeOid) {
        VLOG(3) << "Table rewrite detected for " << table->ToString()
                << " with oid " << oid
                << " and pg_class relfilenode " << relfilenode_col->get().uint32_value()
                << ", docdb relfilenode " << docdb_relfilenodeOid;
        table_found = false;
        table_rewritten = true;
      }
    }
  }

  // Table not found in pg_class. This can only happen in the following cases:
  // 1. Table was created in the current transaction and:
  //   a. the transaction was aborted. BEGIN; CREATE TABLE; ROLLBACK;
  //   b. the table was dropped as well and the transaction was committed.
  //      BEGIN; CREATE TABLE; DROP TABLE; COMMIT;
  //   c. the table was dropped as well and the transaction was aborted.
  //      BEGIN; CREATE TABLE; DROP TABLE; ROLLBACK;
  //   Note that we cannot differentiate between the 1b and 1c cases here since in both the cases,
  //   the table won't be found in the PG catalog.
  // 2. Table existed before the transaction and its deletion went through successfully.
  //    BEGIN; DROP TABLE; COMMIT;
  // 3. The table is an index which existed before the transaction and was dropped as part of table
  //    rewrite of the base table. During table rewrite, the old index tables are not deleted
  //    explicitly. Instead, we rely on the base table deletion to delete the old index tables. As
  //    a result, the old index tables will not be found in the PG catalog but it won't have the
  //    drop table op in the verifier state. So, it will not fall in the case 2.
  //    Example: BEGIN; ALTER INDEX RENAME; TRUNCATE base_table; COMMIT;
  // 4. In some unit tests where --TEST_yb_test_table_rewrite_keep_old_table=true
  //   is set on yb-master and PG GUC yb_test_table_rewrite_keep_old_table is true,
  //   an ALTER TABLE statement that involves a table rewrite will not have
  //   "contains_drop_table_op" set, therefore is_being_deleted_by_ysql_ddl_txn()
  //   is false. If such an ALTER TABLE statement went through successfully, then
  //   the old PG table is deleted from pg_class while the old DocDB table is kept
  //   for testing purpose.
  if (!table_found) {
    *read_restart_ht = VERIFY_RESULT(iter->GetReadRestartData()).restart_time;
    // Case 1.b. and 1.c.
    if (l->is_being_created_by_ysql_ddl_txn() && l->is_being_deleted_by_ysql_ddl_txn()) {
      VLOG(3) << "Ysql transaction for " << table->ToString()
              << " cannot be concluded as commit or rollback as it was created and deleted in the"
              << " same transaction";
      *result = std::nullopt;
      return Status::OK();
    }
    // Case 1.a.
    if (l->is_being_created_by_ysql_ddl_txn()) {
      VLOG(3) << "Ysql Create transaction for " << table->ToString()
              << " detected to have failed as table not found in PG catalog";
      *result = false;
      return Status::OK();
    }
    // Case 2.
    if (l->is_being_deleted_by_ysql_ddl_txn()) {
      VLOG(3) << "Ysql Drop transaction for " << table->ToString()
              << " detected to have succeeded as table not found in PG catalog";
      *result = true;
      return Status::OK();
    }
    // Case 3.
    if (l->is_index()) {
      VLOG(3) << "Ysql transaction for " << table->ToString()
              << " detected to have succeeded as index table not found in PG catalog";
      *result = true;
      return Status::OK();
    }
    // Must be case 4 where alter table resulted in a table rewrite and the old table was
    // successfully deleted from the PG catalog after the DDL transaction completed. If the
    // transaction had aborted, the old table would not exist in the catalog.
    CHECK(FLAGS_TEST_yb_test_table_rewrite_keep_old_table &&
          l->is_being_altered_by_ysql_ddl_txn() &&
          table_rewritten)
        << table->ToString() << ", table_rewritten: " << table_rewritten
        << ", FLAGS_TEST_yb_test_table_rewrite_keep_old_table: "
        << FLAGS_TEST_yb_test_table_rewrite_keep_old_table
        << CollectionToString(l->ysql_ddl_txn_verifier_state());
    *result = true;
    return Status::OK();
  }

  // Table present in PG catalog.
  *read_restart_ht = VERIFY_RESULT(iter->GetReadRestartData()).restart_time;

  if (l->is_being_deleted_by_ysql_ddl_txn()) {
    LOG(INFO) << "Ysql Drop transaction for " << table->ToString()
              << " detected to have failed as table found in PG catalog";
    *result = false;
    return Status::OK();
  }

  if (l->is_being_created_by_ysql_ddl_txn()) {
    VLOG(3) << "Ysql Create transaction for " << table->ToString()
      << " detected to have succeeded as table found in PG catalog";
    *result = true;
    return Status::OK();
  }

  if (!l->is_being_altered_by_ysql_ddl_txn()) {
    // Enrolled by an online schema change step alone, which changes no schema.
    *result = VERIFY_RESULT(
        OnlineSchemaChangeStepCommitted(sys_catalog, *table, l->pb, read_time, read_restart_ht));
    LOG(INFO) << "Online schema change step on " << table->ToString() << " detected to have "
              << (result->has_value() ? (**result ? "committed" : "aborted") : "unknown outcome");
    return Status::OK();
  }

  // Table was being altered. Check whether its current DocDB schema matches
  // that of PG catalog.
  VLOG(3) << "Comparing with the PG schema for alter table";
  // Since the table is not being dropped or created, it must being altered.
  CHECK(l->is_being_altered_by_ysql_ddl_txn());
  const auto& relname_col = row.GetValue(relname_col_id);
  const string& table_name = relname_col->get().string_value();

  const string fail_msg = "Alter transaction on " + table->ToString() + " failed.";
  if (table->name().compare(table_name) != 0) {
    // Table name does not match.
    LOG(INFO) << fail_msg << " Expected table name: " << table->name() << " Table name in PG: "
              << table_name;
    CHECK_EQ(table_name, l->ysql_ddl_txn_verifier_state_first().previous_table_name());
    *result = false;
    return Status::OK();
  }

  vector<PgColumnFields> pg_cols = VERIFY_RESULT(ReadPgAttribute(sys_catalog, table));
  // In DocDB schema, columns are sorted based on 'order'.
  sort(pg_cols.begin(), pg_cols.end(), [](const auto& lhs, const auto& rhs) {
    return lhs.order < rhs.order;
  });

  auto schema = VERIFY_RESULT(table->GetSchema());
  Schema previous_schema;
  RETURN_NOT_OK(
      SchemaFromPB(l->ysql_ddl_txn_verifier_state_first().previous_schema(), &previous_schema));
  // CompareDdlAtomicity takes marked_for_deletion() into comparison. If a column is marked for
  // deletion in the current schema and not in the previous schema, then CompareByDefault would
  // return true which isn't right for correct handling.
  if (schema.Equals(previous_schema, ColumnSchema::CompareDdlAtomicity)) {
    VLOG(3) << "The current DocDB schema is the same as the previous DocDB schema";
    *result = std::nullopt;
    return Status::OK();
  }

  if (MatchPgDocDBSchemaColumns(table, schema, pg_cols)) {
    // The PG catalog schema matches the current DocDB schema. The transaction was a success.
    VLOG(3) << "PG schema matches the current DocDB schema";
    *result = true;
    return Status::OK();
  }

  if (MatchPgDocDBSchemaColumns(table, previous_schema, pg_cols)) {
    // The PG catalog schema matches the DocDB schema of the table prior to this transaction. The
    // transaction must have aborted.
    VLOG(3) << "PG schema matches the previous DocDB schema";
    *result = false;
    return Status::OK();
  }

  // The PG catalog schema does not match either the current schema nor the previous schema. This
  // is an unexpected state, do nothing.
  LOG(WARNING) << "Unexpected state for table " << table->ToString() << " with current schema "
               << schema.ToString() << " and previous schema " << previous_schema.ToString()
               << " and PG catalog schema " << PrintPgCols(pg_cols)
               << ". The transaction verification state is "
               << AsString(l->ysql_ddl_txn_verifier_state());
  return STATUS_FORMAT(Corruption, "Failed to verify DDL transaction for table $0",
                       table->ToString());
}

bool MatchPgDocDBSchemaColumns(
  const scoped_refptr<TableInfo>& table,
  const Schema& schema,
  const vector<PgColumnFields>& pg_cols) {

  const string& fail_msg = "Schema mismatch for table " + table->ToString() + " with schema "
                          + schema.ToString() + " and PG catalog schema " + PrintPgCols(pg_cols);
  std::vector<ColumnSchema> columns = schema.columns();
  // Sort the columns based on the "order" field. This corresponds to PG attnum field. The pg
  // columns will also be sorted on attnum, so the comparison will be easier.
  sort(columns.begin(), columns.end(), [](const auto& lhs, const auto& rhs) {
    return lhs.order() < rhs.order();
  });

  size_t pg_idx = 0;
  for (const auto& col : columns) {
    // 'ybrowid' is a column present only in DocDB. Skip it.
    if (col.name() == "ybrowid" || col.name() == "ybidxbasectid" ||
        col.name() == "ybuniqueidxkeysuffix") {
      continue;
    }

    if (col.marked_for_deletion() && pg_idx < pg_cols.size() &&
        col.order() == pg_cols[pg_idx].order) {
      LOG(INFO) << fail_msg << " Column " << col.name() << " is marked for deletion but found it "
          "in PG catalog";
      return false;
    }

    // The column is marked for deletion on DocDB side. We didn't find it in the PG catalog as
    // expected, so safely skip this column.
    if (col.marked_for_deletion()) {
      continue;
    }

    if (pg_idx >= pg_cols.size()) {
      LOG(INFO) << fail_msg << " Expected num_columns: " << columns.size()
                << " but found num_columns in PG: " << pg_cols.size();
      return false;
    }

    if (col.name().compare(pg_cols[pg_idx].attname) != 0) {
      LOG(INFO) << fail_msg << " Expected column name for attnum: " << pg_cols[pg_idx].order
                << " is :" << col.name() << " but column name at PG is " << pg_cols[pg_idx].attname;
      return false;
    }

    // Verify whether attnum matches.
    if (col.order() != pg_cols[pg_idx].order) {
      LOG(INFO) << fail_msg << " At index " << pg_idx << " expected attnum is " << col.order()
                << " but actual attnum is " << pg_cols[pg_idx].order;
      return false;
    }
    pg_idx++;
  }

  return true;
}

Result<vector<PgColumnFields>> ReadPgAttribute(SysCatalogTable* sys_catalog,
                                               scoped_refptr<TableInfo> table) {
  vector<PgColumnFields> pg_cols;
  RETURN_NOT_OK(sys_catalog->ReadWithRestarts(std::bind(
      &ReadPgAttributeWithReadTime, sys_catalog, table, std::placeholders::_1,
      &pg_cols, std::placeholders::_2)));
  return pg_cols;
}

Status ReadPgAttributeWithReadTime(
    SysCatalogTable* sys_catalog,
    const scoped_refptr<TableInfo>& table,
    const ReadHybridTime& read_time,
    vector<PgColumnFields>* pg_cols,
    HybridTime* read_restart_ht) {
  // Build schema using values read from pg_attribute.

  const PgOid database_oid = VERIFY_RESULT(GetPgsqlDatabaseOidByTableId(table->id()));
  const PgOid table_oid = VERIFY_RESULT(table->GetPgTableOid());
  auto read_data =
      VERIFY_RESULT(sys_catalog->TableReadData(database_oid, kPgAttributeTableOid, read_time));
  const auto attrelid_col_id = VERIFY_RESULT(read_data.ColumnByName("attrelid")).rep();
  const auto attname_col_id = VERIFY_RESULT(read_data.ColumnByName("attname")).rep();
  const auto atttypid_col_id = VERIFY_RESULT(read_data.ColumnByName("atttypid")).rep();
  const auto attnum_col_id = VERIFY_RESULT(read_data.ColumnByName("attnum")).rep();

  dockv::ReaderProjection projection(
      read_data.schema(), { attrelid_col_id, attnum_col_id, attname_col_id, atttypid_col_id });
  RequestScope request_scope;
  auto iter =
      VERIFY_RESULT(GetPgCatalogTableScanIterator(
          sys_catalog, read_data, table_oid, projection, &request_scope));

  qlexpr::QLTableRow row;
  while (VERIFY_RESULT(iter->FetchNext(&row))) {
    const auto& attname_col = row.GetValue(attname_col_id);
    const auto& atttypid_col = row.GetValue(atttypid_col_id);
    const auto& attnum_col = row.GetValue(attnum_col_id);
    if (!attname_col || !atttypid_col || !attnum_col) {
      std::string corrupted_col =
        !attname_col ? "attname" : !atttypid_col ? "atttypid" : "attnum";
      return STATUS_FORMAT(
          Corruption,
          "Could not read $0 column from pg_attribute for attrelid: $1 database_oid: $2",
          corrupted_col, table_oid, database_oid);
    }

    const int32_t attnum = attnum_col->get().int16_value();
    if (attnum < 0) {
      // Ignore system columns.
      VLOG(3) << "Ignoring system column (attnum = " << attnum_col->get().int16_value()
              << ") for attrelid:" << table_oid;
      continue;
    }
    string attname = attname_col->get().string_value();
    PgOid atttypid = atttypid_col->get().uint32_value();
    if (atttypid == 0) {
      // Ignore dropped columns.
      VLOG(3) << "Ignoring dropped column " << attname << " (atttypid = 0)"
              << " for attrelid:" << table_oid;
      continue;
    }
    VLOG(3) << "attrelid: " << table_oid << " attname: " << attname << " atttypid: " << atttypid;
    pg_cols->emplace_back(attnum, attname);
  }

  *read_restart_ht = VERIFY_RESULT(iter->GetReadRestartData()).restart_time;
  return Status::OK();
}

// The master's clock: CatalogManager::Clock() is only public through SnapshotCoordinatorContext.
server::Clock* MasterClock(CatalogManager& catalog_manager) {
  return static_cast<SnapshotCoordinatorContext&>(catalog_manager).Clock();
}
} // namespace

PollTransactionStatusBase::PollTransactionStatusBase(
    const TransactionMetadata& transaction, std::shared_future<client::YBClient*> client_future,
    const std::string& description, server::Clock* clock)
    : transaction_(transaction),
      description_(description),
      client_future_(std::move(client_future)),
      clock_(clock) {
  sync_.StatusCB(Status::OK());
}

std::string PollTransactionStatusBase::LogPrefix() const {
  return Format("DDL verification $0: ", description_);
}

PollTransactionStatusBase::~PollTransactionStatusBase() {
  std::lock_guard l(rpc_mutex_);
  DCHECK(shutdown_) << "Shutdown not invoked";
}

void PollTransactionStatusBase::Shutdown() {
  std::lock_guard l(rpc_mutex_);

  rpcs_.Shutdown();
  // Shutdown times out after waiting a certain amount of time. The callback requires both this and
  // the Rpcs to be valid, so wait for it to complete.
  CHECK_OK(sync_.Wait());

  shutdown_ = true;
}

Status PollTransactionStatusBase::VerifyTransaction() {
  if (FLAGS_TEST_skip_transaction_verification) {
    return Status::OK();
  }

  if (FLAGS_TEST_ysql_ddl_fail_transaction_status_poll) {
    return STATUS(IllegalState, "Injected transaction status poll failure for testing");
  }

  YB_LOG_EVERY_N_SECS(INFO, 1) << LogPrefix() << "Verifying Transaction " << transaction_;

  tserver::GetTransactionStatusRequestPB req;
  req.set_tablet_id(transaction_.status_tablet);
  req.add_transaction_id()->assign(
      pointer_cast<const char*>(transaction_.transaction_id.data()),
      transaction_.transaction_id.size());

  auto client = client_future_.get();
  if (!client) {
    return STATUS_FORMAT(IllegalState,
        "Shutting down. Cannot send GetTransactionStatus: $0", transaction_);
  }

  RETURN_NOT_OK(sync_.Wait());

  std::lock_guard l(rpc_mutex_);
  SCHECK(
      !shutdown_, IllegalState, "Task has been shut down. Cannot send GetTransactionStatus: $0",
      transaction_);

  // Prepare the rpc after checking if it is shutting down in case it returns because of
  // client is null and leave the reserved rpc as uninitialized.
  auto rpc_handle = rpcs_.Prepare();
  if (rpc_handle == rpcs_.InvalidHandle()) {
    return STATUS_FORMAT(IllegalState,
        "Shutting down. Cannot send GetTransactionStatus: $0", transaction_);
  }
  // We need to query the TransactionCoordinator here.  Can't use TransactionStatusResolver in
  // TransactionParticipant since this TransactionMetadata may not have any actual data flushed yet.
  // Clear sync_ only once this rpc is certain to be sent, so that every path returning above leaves
  // it signaled and a concurrent Shutdown() is not left waiting for a callback that never runs.
  sync_.Reset();
  auto sync_cb = sync_.AsStdStatusCallback();
  auto callback = [this, rpc_handle, user_cb = std::move(sync_cb)](
                      Status status, const tserver::GetTransactionStatusResponsePB& resp) {
    auto retained = rpcs_.Unregister(rpc_handle);
    TransactionReceived(std::move(status), resp);
    user_cb(Status::OK());
  };
  *rpc_handle = client::GetTransactionStatus(
      TransactionRpcDeadline(), nullptr /* tablet */, client, &req, std::move(callback));
  (**rpc_handle).SendRpc();
  return Status::OK();
}

void PollTransactionStatusBase::TransactionReceived(
    Status txn_status, const tserver::GetTransactionStatusResponsePB& resp) {
  if (RandomActWithProbability(FLAGS_TEST_ysql_ddl_transaction_verification_failure_probability)) {
    LOG(ERROR) << "Injecting failure for transaction polling";
    TransactionPending();
    return;
  }

  if (!txn_status.ok()) {
    LOG_WITH_PREFIX(WARNING) << "Transaction Status attempt (" << transaction_
                             << ") failed with status " << txn_status;
    TransactionPending();
    return;
  }
  if (clock_ && resp.has_propagated_hybrid_time()) {
    clock_->Update(HybridTime(resp.propagated_hybrid_time()));
  }
  if (resp.has_error()) {
    const Status s = StatusFromPB(resp.error().status());
    LOG_WITH_PREFIX(WARNING) << "Transaction Status attempt failed with error code "
                             << tserver::TabletServerErrorPB::Code_Name(resp.error().code()) << s;
    TransactionPending();
    return;
  }
  YB_LOG_EVERY_N_SECS(INFO, 1) << LogPrefix() << "Got Response for " << transaction_
                               << ", resp: " << resp.ShortDebugString();
  bool is_pending = (resp.status_size() == 0);
  for (int i = 0; i < resp.status_size() && !is_pending; ++i) {
    // NOTE: COMMITTED state is also "pending" because we need APPLIED.
    is_pending = resp.status(i) == TransactionStatus::PENDING ||
                 resp.status(i) == TransactionStatus::COMMITTED;
  }
  if (is_pending) {
    TransactionPending();
    return;
  }
  // If this transaction isn't pending, then the transaction is in a terminal state.
  // Note: We ignore the resp.status() now, because it could be ABORT'd but actually a SUCCESS.
  // Determine whether the transaction was a success by comparing with the PG schema.
  LOG_WITH_PREFIX(INFO) << "Txn reached terminal state, " << transaction_
                        << ", resp: " << resp.ShortDebugString();

  // GetTransactionStatus is only called from VerifyTransaction.
  // VerifyTransaction adds only one transaction id to the request.
  bool aborted = (resp.status_size() > 0 && resp.status(0) == TransactionStatus::ABORTED);
  FinishPollTransaction(aborted);
}

NamespaceVerificationTask::NamespaceVerificationTask(
    CatalogManager& catalog_manager, scoped_refptr<NamespaceInfo> ns,
    const TransactionMetadata& transaction, std::function<void(Result<bool>)> complete_callback,
    SysCatalogTable* sys_catalog, std::shared_future<client::YBClient*> client_future,
    rpc::Messenger& messenger, const LeaderEpoch& epoch)
    : MultiStepNamespaceTaskBase(
          catalog_manager, *catalog_manager.AsyncTaskPool(), messenger, *ns, epoch),
      PollTransactionStatusBase(
          transaction, std::move(client_future), ns->ToString(), MasterClock(catalog_manager)),
      sys_catalog_(*sys_catalog) {
  completion_callback_ = [this,
                          complete_callback = std::move(complete_callback)](const Status& status) {
    if (!status.ok()) {
      complete_callback(status);
    } else {
      complete_callback(entry_exists_);
    }
  };
}

void NamespaceVerificationTask::CreateAndStartTask(
    CatalogManager& catalog_manager,
    scoped_refptr<NamespaceInfo> ns,
    const TransactionMetadata& transaction,
    std::function<void(Result<bool>)> complete_callback,
    SysCatalogTable* sys_catalog,
    std::shared_future<client::YBClient*> client_future,
    rpc::Messenger& messenger,
    const LeaderEpoch& epoch) {

  auto task = std::make_shared<NamespaceVerificationTask>(catalog_manager, ns, transaction,
                                                          std::move(complete_callback),
                                                          sys_catalog,
                                                          std::move(client_future),
                                                          messenger, epoch);

  task->Start();
}

Status NamespaceVerificationTask::FirstStep() {
  // Schedule verify transaction with some delay.
  this->ScheduleNextStepWithDelay([this] {
    return VerifyTransaction();
  }, "VerifyTransaction", MonoDelta::FromMilliseconds(FLAGS_ysql_transaction_bg_task_wait_ms));
  return Status::OK();
}

void NamespaceVerificationTask::TransactionPending() {
  this->ScheduleNextStep([this] {
    return VerifyTransaction();
  }, "VerifyTransaction");
}

void NamespaceVerificationTask::FinishPollTransaction(bool /*aborted*/) {
  ScheduleNextStep(
    std::bind(&NamespaceVerificationTask::CheckNsExists, this),
    "CheckNsExists");
}

Status NamespaceVerificationTask::CheckNsExists() {
  const auto pg_table_id = GetPgsqlTableId(atoi(kSystemNamespaceId), kPgDatabaseTableOid);
  const PgOid database_oid = VERIFY_RESULT(GetPgsqlDatabaseOid(namespace_info_.id()));
  entry_exists_ = VERIFY_RESULT(
      PgEntryExists(sys_catalog_, pg_table_id, database_oid, std::nullopt /* relfilenodeoid */));

  Complete();
  return Status::OK();
}

Status NamespaceVerificationTask::ValidateRunnable() {
  RETURN_NOT_OK(MultiStepNamespaceTaskBase::ValidateRunnable());
  const auto& l = namespace_info_.LockForRead();
  SCHECK(
      l->pb.has_transaction(), IllegalState,
      "Namespace $0 is not being modified by any transaction", namespace_info_.ToString());
  SCHECK_EQ(
      l->pb.state(), SysNamespaceEntryPB::RUNNING, Aborted,
      Format(
          "Invalid Namespace state ($0), abandoning transaction GC work for $1",
          SysNamespaceEntryPB_State_Name(l->pb.state()), namespace_info_.ToString()));
  return Status::OK();
}

void NamespaceVerificationTask::TaskCompleted(const Status& status) {
  MultiStepNamespaceTaskBase::TaskCompleted(status);
  Shutdown();
}

void NamespaceVerificationTask::PerformAbort() {
  MultiStepNamespaceTaskBase::PerformAbort();
  Shutdown();
}

TableSchemaVerificationTask::TableSchemaVerificationTask(
    CatalogManager& catalog_manager, scoped_refptr<TableInfo> table,
    const TransactionMetadata& transaction,
    std::function<void(Result<std::optional<bool>>)> complete_callback,
    SysCatalogTable* sys_catalog, std::shared_future<client::YBClient*> client_future,
    rpc::Messenger& messenger, const LeaderEpoch& epoch, bool ddl_atomicity_enabled)
    : MultiStepTableTaskBase(
          catalog_manager, *catalog_manager.AsyncTaskPool(), messenger, std::move(table), epoch),
      PollTransactionStatusBase(
          transaction, std::move(client_future), table_info_->ToString(),
          MasterClock(catalog_manager)),
      sys_catalog_(*sys_catalog),
      ddl_atomicity_enabled_(ddl_atomicity_enabled) {
  completion_callback_ = [this,
                          complete_callback = std::move(complete_callback)](const Status& status) {
    if (!status.ok()) {
      complete_callback(status);
    } else {
      complete_callback(is_committed_);
    }
  };
}

void TableSchemaVerificationTask::CreateAndStartTask(
    CatalogManager& catalog_manager,
    scoped_refptr<TableInfo> table,
    const TransactionMetadata& transaction,
    std::function<void(Result<std::optional<bool>>)> complete_callback,
    SysCatalogTable* sys_catalog,
    std::shared_future<client::YBClient*> client_future,
    rpc::Messenger& messenger,
    const LeaderEpoch& epoch,
    bool ddl_atomicity_enabled) {

  auto task = std::make_shared<TableSchemaVerificationTask>(
      catalog_manager, table, transaction, complete_callback, sys_catalog,
      std::move(client_future), messenger, epoch, ddl_atomicity_enabled);

  task->Start();
}

Status TableSchemaVerificationTask::FirstStep() {
  // Schedule verify transaction with some delay.
  this->ScheduleNextStepWithDelay([this] {
    return VerifyTransaction();
  }, "VerifyTransaction", MonoDelta::FromMilliseconds(FLAGS_ysql_transaction_bg_task_wait_ms));
  return Status::OK();
}

void TableSchemaVerificationTask::TransactionPending() {
  this->ScheduleNextStep([this] {
    return VerifyTransaction();
  }, "VerifyTransaction");
}

Status TableSchemaVerificationTask::ValidateRunnable() {
  RETURN_NOT_OK(MultiStepTableTaskBase::ValidateRunnable());
  if (!ddl_atomicity_enabled_) {
    return Status::OK();
  }
  auto l = table_info_->LockForRead();
  if (!l->has_ysql_ddl_txn_verifier_state()) {
    return Status::OK();
  }
  SCHECK(VERIFY_RESULT(l->is_being_modified_by_ddl_transaction(transaction_.transaction_id)),
         IllegalState,
         "Table $0 is being modified by transaction $1, not $2", table_info_->ToString(),
             l->GetCurrentDdlTransactionId(), transaction_.transaction_id);
  SCHECK(table_info_->is_running(), IllegalState, "Task $0 failed since table is in state $1",
      description(), l->state_name());
  return Status::OK();
}

void TableSchemaVerificationTask::FinishPollTransaction(bool /*aborted*/) {
  ScheduleNextStep([this] {
    return ddl_atomicity_enabled_ ? CompareSchema() : CheckTableExists();
  }, "Compare Schema");
}

Status TableSchemaVerificationTask::FinishTask(Result<std::optional<bool>> is_committed) {
  RETURN_NOT_OK(is_committed);

  is_committed_ = *is_committed;
  Complete();
  return Status::OK();
}

Status TableSchemaVerificationTask::CheckTableExists() {
  if (!table_info_->IsColocationParentTable()) {
    // Check that pg_class still has an entry for the table.
    const PgOid database_oid = VERIFY_RESULT(GetPgsqlDatabaseOidByTableId(table_info_->id()));
    const auto pg_class_table_id = GetPgsqlTableId(database_oid, kPgClassTableOid);

    PgOid pg_table_oid = VERIFY_RESULT(table_info_->GetPgTableOid());
    PgOid relfilenode_oid = VERIFY_RESULT(table_info_->GetPgRelfilenodeOid());

    return FinishTask(PgEntryExists(
        sys_catalog_, pg_class_table_id, pg_table_oid,
        // If relfilenode_oid is the same as pg table oid, this is isn't a rewritten table and
        // we don't need to perform additional checks on the relfilenode column.
        relfilenode_oid == pg_table_oid ? std::nullopt : std::make_optional(relfilenode_oid)));
  }
  // The table we have is a dummy parent table, hence not present in YSQL.
  // We need to check a tablegroup instead.
  const auto tablegroup_id = GetTablegroupIdFromParentTableId(table_info_->id());
  const PgOid database_oid = VERIFY_RESULT(GetPgsqlDatabaseOidByTablegroupId(tablegroup_id));
  const auto pg_yb_tablegroup_table_id = GetPgsqlTableId(database_oid, kPgYbTablegroupTableOid);
  const PgOid tablegroup_oid = VERIFY_RESULT(GetPgsqlTablegroupOid(tablegroup_id));

  return FinishTask(PgEntryExists(
      sys_catalog_, pg_yb_tablegroup_table_id, tablegroup_oid, std::nullopt /* relfilenode_oid */));
}

Status TableSchemaVerificationTask::CompareSchema() {
  // If the transaction was a success, we need to compare the schema of the table in PG catalog
  // with the schema in DocDB.
  return FinishTask(PgSchemaChecker(sys_catalog_, table_info_));
}

void TableSchemaVerificationTask::TaskCompleted(const Status& status) {
  MultiStepTableTaskBase::TaskCompleted(status);
  Shutdown();
}

void TableSchemaVerificationTask::PerformAbort() {
  MultiStepTableTaskBase::PerformAbort();
  Shutdown();
}

// --- PublicationVerificationTask ---

PublicationVerificationTask::PublicationVerificationTask(
    CatalogManager& catalog_manager, std::shared_ptr<CdcsdkPublicationDdlStateInfo> ddl_state,
    const TransactionMetadata& transaction, std::function<void(Result<bool>)> complete_callback,
    SysCatalogTable* sys_catalog, std::shared_future<client::YBClient*> client_future,
    rpc::Messenger& messenger, const LeaderEpoch& epoch)
    : MultiStepCatalogEntityTask(
          catalog_manager.GetValidateEpochFunc(), *catalog_manager.AsyncTaskPool(), messenger,
          *ddl_state, epoch),
      PollTransactionStatusBase(transaction, std::move(client_future), ddl_state->id()),
      catalog_manager_(catalog_manager),
      ddl_state_(std::move(ddl_state)),
      sys_catalog_(*sys_catalog) {
  completion_callback_ = [this,
                          complete_callback = std::move(complete_callback)](const Status& status) {
    if (!status.ok()) {
      complete_callback(status);
    } else {
      complete_callback(committed_);
    }
  };
}

void PublicationVerificationTask::CreateAndStartTask(
    CatalogManager& catalog_manager, std::shared_ptr<CdcsdkPublicationDdlStateInfo> ddl_state,
    const TransactionMetadata& transaction, std::function<void(Result<bool>)> complete_callback,
    SysCatalogTable* sys_catalog, std::shared_future<client::YBClient*> client_future,
    rpc::Messenger& messenger, const LeaderEpoch& epoch) {
  auto task = std::make_shared<PublicationVerificationTask>(
      catalog_manager, std::move(ddl_state), transaction, std::move(complete_callback), sys_catalog,
      std::move(client_future), messenger, epoch);
  task->Start();
}

Status PublicationVerificationTask::FirstStep() {
  // Schedule verify transaction with some delay.
  this->ScheduleNextStepWithDelay(
      [this] { return VerifyTransaction(); }, "VerifyTransaction",
      MonoDelta::FromMilliseconds(FLAGS_ysql_transaction_bg_task_wait_ms));
  return Status::OK();
}

void PublicationVerificationTask::TransactionPending() {
  this->ScheduleNextStep([this] { return VerifyTransaction(); }, "VerifyTransaction");
}

Status PublicationVerificationTask::ValidateRunnable() {
  RETURN_NOT_OK(MultiStepCatalogEntityTask::ValidateRunnable());
  // The tserver's commit/abort report may have resolved the record already.
  const auto state = ddl_state_->LockForRead()->pb.state();
  SCHECK(
      !ddl_state_->deleted() && (state == SysCdcsdkPublicationDdlStateEntryPB::IN_PROGRESS ||
                                 state == SysCdcsdkPublicationDdlStateEntryPB::AWAITING_COMMIT),
      IllegalState, Format("Publication DDL $0 is already resolved", ddl_state_->id()));
  return Status::OK();
}

void PublicationVerificationTask::FinishPollTransaction(bool /*aborted*/) {
  ScheduleNextStep(
      std::bind(&PublicationVerificationTask::CheckPublication, this), "CheckPublication");
}

Status PublicationVerificationTask::CheckPublication() {
  SysCdcsdkPublicationDdlStateEntryPB pb;
  {
    auto l = ddl_state_->LockForRead();
    pb = l->pb;
  }

  // A finished transaction's status cannot tell an applied commit from an abort, so look for the
  // DDL's effect in the catalog instead. The DDL is atomic: finding any one of its changes means
  // all of them committed.
  const auto database_oid = VERIFY_RESULT(GetPgsqlDatabaseOid(pb.namespace_id()));
  const auto publications = VERIFY_RESULT(sys_catalog_.ReadPgPublicationInfo(database_oid));
  const auto publication =
      std::find_if(publications.begin(), publications.end(), [&pb](const auto& oid_and_info) {
        return oid_and_info.second.pub_name == pb.publication_name();
      });
  committed_ = false;
  if (publication != publications.end()) {
    // The RPC refuses a DDL with no tables to add.
    DCHECK(!pb.table_id_to_add().empty());
    // Compare relation oids, which a table rewrite keeps, not DocDB ids, which it changes. A table
    // rewritten since the DDL is still found under its old DocDB id, because the rewrite keeps the
    // old table hidden while a slot has it. An id that is gone was in no slot, so a wrong verdict
    // for it undoes nothing.
    std::vector<PgOid> relation_oids_to_add;
    for (const auto& table_id : pb.table_id_to_add()) {
      if (const auto table = catalog_manager_.GetTableInfo(table_id)) {
        relation_oids_to_add.push_back(VERIFY_RESULT(table->GetPgTableOid()));
      }
    }
    const auto members = VERIFY_RESULT(sys_catalog_.ReadPgPublicationRelInfo(database_oid));
    if (const auto it = members.find(publication->first); it != members.end()) {
      committed_ = std::ranges::any_of(relation_oids_to_add, [&it](PgOid relation_oid) {
        return std::ranges::find(it->second, relation_oid) != it->second.end();
      });
    }
  }

  LOG(INFO) << "The transaction of publication DDL " << ddl_state_->id() << " has finished, "
            << (committed_ ? "committed" : "aborted") << " according to the catalog";
  Complete();
  return Status::OK();
}

void PublicationVerificationTask::TaskCompleted(const Status& status) {
  MultiStepCatalogEntityTask::TaskCompleted(status);
  Shutdown();
}

void PublicationVerificationTask::PerformAbort() {
  MultiStepCatalogEntityTask::PerformAbort();
  Shutdown();
}

// --- DdlRequesterLivenessTask ---

DdlRequesterLivenessTask::DdlRequesterLivenessTask(
    CatalogManager& catalog_manager,
    scoped_refptr<TableInfo> table,
    const TransactionMetadata& transaction,
    BackgroundDdlCallbacks callbacks,
    std::shared_future<client::YBClient*> client_future,
    rpc::Messenger& messenger,
    const LeaderEpoch& epoch)
    : MultiStepTableTaskBase(
          catalog_manager, *catalog_manager.AsyncTaskPool(), messenger, std::move(table), epoch),
      PollTransactionStatusBase(
          transaction, std::move(client_future), table_info_->ToString(),
          MasterClock(catalog_manager)),
      callbacks_(std::move(callbacks)) {}

std::shared_ptr<DdlRequesterLivenessTask> DdlRequesterLivenessTask::CreateAndStartTask(
    CatalogManager& catalog_manager,
    scoped_refptr<TableInfo> table,
    const TransactionMetadata& transaction,
    BackgroundDdlCallbacks callbacks,
    std::shared_future<client::YBClient*> client_future,
    rpc::Messenger& messenger,
    const LeaderEpoch& epoch) {
  auto task = std::make_shared<DdlRequesterLivenessTask>(
      catalog_manager, std::move(table), transaction, std::move(callbacks),
      std::move(client_future), messenger, epoch);
  task->Start();
  return task;
}

std::string DdlRequesterLivenessTask::description() const {
  return Format("DdlRequesterLivenessTask for $0", table_info_->id());
}

Status DdlRequesterLivenessTask::FirstStep() {
  ScheduleNextStepWithDelay(
      [this] { return VerifyTransaction(); }, "VerifyTransaction",
      MonoDelta::FromSeconds(FLAGS_ddl_requester_liveness_check_interval_secs));
  return Status::OK();
}

void DdlRequesterLivenessTask::TransactionPending() {
  if (callbacks_.done_()) {
    // We're inside the GetTransactionStatus RPC callback. Calling Complete() directly here
    // would deadlock: Complete() -> TaskCompleted() -> Shutdown() -> sync_.Wait() blocks
    // because the callback's user_cb (which signals sync_) hasn't fired yet.
    // Schedule asynchronously so user_cb fires first.
    ScheduleNextStep(
        [this] {
          Complete();
          return Status::OK();
        },
        "CompleteLivenessTask");
    return;
  }
  ScheduleNextStepWithDelay(
      [this] { return VerifyTransaction(); }, "VerifyTransaction",
      MonoDelta::FromSeconds(FLAGS_ddl_requester_liveness_check_interval_secs));
}

void DdlRequesterLivenessTask::FinishPollTransaction(bool aborted) {
  // We're inside the GetTransactionStatus RPC callback. Calling Complete() directly here
  // would deadlock: Complete() -> TaskCompleted() -> Shutdown() -> sync_.Wait() blocks
  // because the callback's user_cb (which signals sync_) hasn't fired yet.
  // Schedule asynchronously so user_cb fires first.
  ScheduleNextStep(
      [this, aborted] {
        Complete();
        if (aborted && !callbacks_.done_()) {
          LOG(INFO) << "DdlRequesterLivenessTask: requester transaction aborted for "
                    << table_info_->id() << ", aborting background DDL operation";
          auto s = callbacks_.abort_();
          if (!s.ok()) {
            LOG(ERROR) << "Failed to abort background DDL operation for table "
                       << table_info_->id() << " after requester death: " << s;
          }
        }
        return Status::OK();
      },
      "CompleteLivenessTask");
}

void DdlRequesterLivenessTask::TaskCompleted(const Status& status) {
  Shutdown();
}

Status DdlRequesterLivenessTask::ValidateRunnable() {
  if (callbacks_.done_()) {
    return STATUS(Aborted, "Background DDL operation is done, stopping liveness monitor");
  }
  return Status::OK();
}

void DdlRequesterLivenessTask::PerformAbort() {
  MultiStepTableTaskBase::PerformAbort();  // Cancels the reactor-scheduled poll timer.
  Shutdown();  // Cancels any in-flight GetTransactionStatus RPC.
}

}  // namespace master
}  // namespace yb
