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

#include "yb/integration-tests/cdcsdk_test_base.h"

#include <string>
#include <boost/assign.hpp>
#include <gtest/gtest.h>

#include "yb/cdc/cdc_service.proxy.h"

#include "yb/client/client.h"
#include "yb/client/meta_cache.h"
#include "yb/client/schema.h"
#include "yb/client/table_handle.h"
#include "yb/client/yb_table_name.h"

#include "yb/common/common.pb.h"

#include "yb/gutil/strings/util.h"
#include "yb/integration-tests/mini_cluster.h"

#include "yb/master/xcluster_consumer_registry_service.h"
#include "yb/master/master_client.pb.h"
#include "yb/master/master_ddl.pb.h"
#include "yb/master/master_ddl.proxy.h"
#include "yb/master/master_defaults.h"
#include "yb/master/master_replication.proxy.h"
#include "yb/master/mini_master.h"
#include "yb/master/sys_catalog_initialization.h"
#include "yb/master/sys_catalog_constants.h"

#include "yb/rpc/rpc_controller.h"

#include "yb/tablet/tablet.h"
#include "yb/tablet/tablet_peer.h"

#include "yb/tserver/mini_tablet_server.h"
#include "yb/tserver/tablet_server.h"
#include "yb/tserver/ts_tablet_manager.h"

#include "yb/util/format.h"
#include "yb/util/status_format.h"
#include "yb/util/test_util.h"

#include "yb/yql/pgwrapper/libpq_utils.h"
#include "yb/yql/pgwrapper/pg_wrapper.h"

using std::string;

DECLARE_bool(ysql_enable_pack_full_row_update);
DECLARE_string(pgsql_proxy_bind_address);
DECLARE_bool(cdc_enable_implicit_checkpointing);
DECLARE_bool(ysql_yb_enable_listen_notify);
DECLARE_bool(ysql_yb_enable_replication_commands);
DECLARE_uint64(TEST_pg_auth_key);

namespace yb {
using client::YBClient;
using client::YBTableName;

namespace cdc {

std::string GenerateRandomReplicationSlotName() {
  // Generate a unique name for the replication slot as a UUID. Replication slot names cannot
  // contain dash. Hence, we remove them from here.
  auto uuid_without_dash = StringReplace(Uuid::Generate().ToString(), "-", "", true);
  return Format("test_replication_slot_$0", uuid_without_dash);
}

int NumberOfCatalogTablesBeingPolledByCDC() {
  return 4 + (FLAGS_ysql_yb_enable_replication_slot_transactional_ddl
                  ? static_cast<int>(kTxnDdlCatalogTableOids.size())
                  : 0);
}

void AddCatalogTableIdsPolledByCDC(PgOid database_oid, std::unordered_set<TableId>* table_ids) {
  table_ids->insert(GetPgsqlTableId(database_oid, kPgClassTableOid));
  table_ids->insert(GetPgsqlTableId(database_oid, kPgPublicationRelOid));
  table_ids->insert(GetPgsqlTableId(kTemplate1Oid, kPgReplicationOriginOid));
  table_ids->insert(GetPgsqlTableId(database_oid, kPgPublicationOid));
  if (FLAGS_ysql_yb_enable_replication_slot_transactional_ddl) {
    for (const auto table_oid : kTxnDdlCatalogTableOids) {
      table_ids->insert(GetPgsqlTableId(database_oid, table_oid));
    }
  }
}

void CDCSDKTestBase::TearDown() {
  YBTest::TearDown();

  LOG(INFO) << "Destroying cluster for CDCSDK";

  if (test_cluster()) {
    if (test_cluster_.pg_supervisor_) {
      test_cluster_.pg_supervisor_->Stop();
    }
    test_cluster_.mini_cluster_->Shutdown();
    test_cluster_.mini_cluster_.reset();
  }
  test_cluster_.client_.reset();
}

std::unique_ptr<CDCServiceProxy> CDCSDKTestBase::GetCdcProxy() {
  YBClient* client_ = test_client();
  const auto mini_server = test_cluster()->mini_tablet_servers().front();
  std::unique_ptr<CDCServiceProxy> proxy = std::make_unique<CDCServiceProxy>(
      &client_->proxy_cache(), HostPort::FromBoundEndpoint(mini_server->bound_rpc_addr()));
  return proxy;
}

// Create a test database to work on.
Status CDCSDKTestBase::CreateDatabase(
    PostgresMiniCluster* cluster, const std::string& namespace_name, bool colocated) {
  auto conn = VERIFY_RESULT(cluster->Connect());
  RETURN_NOT_OK(conn.ExecuteFormat(
      "CREATE DATABASE $0$1", namespace_name, colocated ? " with colocation = true" : ""));
  return Status::OK();
}

// Set up a cluster with the specified parameters.
Status CDCSDKTestBase::SetUpWithParams(
    uint32_t replication_factor, uint32_t num_masters, bool colocated,
    bool cdc_populate_safepoint_record, bool set_pgsql_proxy_bind_address,
    bool requires_fresh_db) {
  master::SetDefaultInitialSysCatalogSnapshotFlags();
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_enable_ysql) = true;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_master_auto_run_initdb) = true;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_hide_pg_catalog_table_creation_logs) = true;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_replication_factor) = replication_factor;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_enable_pack_full_row_update) = true;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_cdc_populate_safepoint_record) = cdc_populate_safepoint_record;
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_cdc_enable_implicit_checkpointing) = true;
  // Set max_replication_slots to a large value so that we don't run out of them during tests and
  // don't have to do cleanups after every test case.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_max_replication_slots) = 500;
  // All tservers share the one PG, so whichever tserver the master leader picks can run the
  // LISTEN/NOTIFY bootstrap. Each tserver overwrites the "postgres" auth key as it starts, so
  // force an identical key, as XClusterYsqlTestBase::InitFlags does.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_pg_auth_key) =
      RandomUniformInt<uint64_t>(1, std::numeric_limits<uint64_t>::max());
  set_pgsql_proxy_bind_address = true;

  MiniClusterOptions opts;
  opts.num_masters = num_masters;
  opts.num_tablet_servers = replication_factor;
  opts.cluster_id = "cdcsdk_cluster";

  test_cluster_.mini_cluster_ = std::make_unique<MiniCluster>(opts);

  size_t pg_ts_idx = 0;
  uint16_t pg_port = 0;
  if (set_pgsql_proxy_bind_address) {
    // Randomly select the tserver index that will serve the postgres proxy.
    pg_ts_idx = RandomUniformInt<size_t>(0, opts.num_tablet_servers - 1);
    const std::string pg_addr = server::TEST_RpcAddress(pg_ts_idx + 1, server::Private::kTrue);
    // The 'pgsql_proxy_bind_address' flag must be set before starting the cluster. Each
    // tserver will store this address when it starts.
    pg_port = test_cluster_.mini_cluster_->AllocateFreePort();
    auto host_port = HostPort(pg_addr, pg_port);
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_pgsql_proxy_bind_address) = host_port.ToString();
    test_cluster_.mini_cluster_->SetPgTServerSelected(pg_ts_idx, host_port);
  }

  RETURN_NOT_OK(test_cluster()->Start());
  RETURN_NOT_OK(test_cluster()->WaitForTabletServerCount(replication_factor));
  RETURN_NOT_OK(WaitForInitDb(test_cluster()));
  test_cluster_.client_ = VERIFY_RESULT(test_cluster()->CreateClient());
  if (set_pgsql_proxy_bind_address) {
    RETURN_NOT_OK(test_cluster_.InitPostgres(pg_ts_idx, pg_port));
  } else {
    RETURN_NOT_OK(test_cluster_.InitPostgres());
  }
  auto pg_ts = test_cluster_.mini_cluster_->mini_tablet_server(test_cluster_.pg_ts_idx_);
  RETURN_NOT_OK(pg_ts->StartPgIfConfigured());

  // Pick the database the test runs against.  Reuse the snapshot-baked "yugabyte"
  // database unless the test needs an isolated one (colocated, or explicit opt-in via
  // requires_fresh_db).  Skipping CreateDatabase here saves the ~10s CopyPgsqlSysTables
  // cost for the vast majority of CDC tests.
  if (colocated || requires_fresh_db) {
    test_namespace_name = "test_namespace";
    RETURN_NOT_OK(CreateDatabase(&test_cluster_, test_namespace_name, colocated));
  } else {
    test_namespace_name = kDefaultYsqlDatabaseName;
  }

  cdc_proxy_ = GetCdcProxy();

  // The bootstrap creates a publication, which fails while replication commands are off.
  if (FLAGS_ysql_yb_enable_listen_notify && FLAGS_ysql_yb_enable_replication_commands) {
    // The bootstrap's DDL is streamed from the catalog tablet if it lands after stream creation.
    RETURN_NOT_OK(pgwrapper::WaitForListenNotifyBootstrap(
        [this] { return test_cluster_.ConnectToDB(master::kYbSystemDbName); }));
  }

  LOG(INFO) << "Cluster created successfully for CDCSDK";
  return Status::OK();
}

Result<google::protobuf::RepeatedPtrField<master::TabletLocationsPB>>
    CDCSDKTestBase::SetUpWithOneTablet(
        uint32_t replication_factor, uint32_t num_masters, bool colocated) {

  RETURN_NOT_OK(SetUpWithParams(replication_factor, num_masters, colocated));
  auto table = VERIFY_RESULT(CreateTable(&test_cluster_, test_namespace_name, kTableName));
  google::protobuf::RepeatedPtrField<master::TabletLocationsPB> tablets;
  RETURN_NOT_OK(test_client()->GetTablets(table, 0, &tablets, nullptr));
  SCHECK_EQ(tablets.size(), 1, InternalError, "Only 1 tablet was expected");

  return tablets;
}

Result<YBTableName> CDCSDKTestBase::GetTable(
    PostgresMiniCluster* cluster, const std::string& namespace_name, const std::string& table_name,
    bool verify_table_name, bool exclude_system_tables) {
  master::ListTablesRequestPB req;
  master::ListTablesResponsePB resp;

  req.set_name_filter(table_name);
  req.mutable_namespace_()->set_name(namespace_name);
  req.mutable_namespace_()->set_database_type(YQL_DATABASE_PGSQL);
  if (!exclude_system_tables) {
    req.set_exclude_system_tables(true);
    req.add_relation_type_filter(master::USER_TABLE_RELATION);
  }

  master::MasterDdlProxy master_proxy(
      &cluster->client_->proxy_cache(),
      VERIFY_RESULT(cluster->mini_cluster_->GetLeaderMasterBoundRpcAddr()));

  rpc::RpcController rpc;
  rpc.set_timeout(MonoDelta::FromSeconds(kRpcTimeout));
  RETURN_NOT_OK(master_proxy.ListTables(req, &resp, &rpc));
  if (resp.has_error()) {
    return STATUS(IllegalState, "Failed listing tables");
  }

  // Now need to find the table and return it.
  for (const auto& table : resp.tables()) {
    // If !verify_table_name, just return the first table.
    if (!verify_table_name ||
        (table.name() == table_name && table.namespace_().name() == namespace_name)) {
      YBTableName yb_table;
      yb_table.set_table_id(table.id());
      yb_table.set_namespace_id(table.namespace_().id());
      yb_table.set_table_name(table.name());
      return yb_table;
    }
  }
  return STATUS_FORMAT(
      IllegalState, "Unable to find table $0 in namespace $1", table_name, namespace_name);
}

Result<YBTableName> CDCSDKTestBase::CreateTable(
    PostgresMiniCluster* cluster, const std::string& namespace_name, const std::string& table_name,
    const uint32_t num_tablets, const bool add_primary_key, bool colocated, const int table_oid,
    const bool enum_value, const std::string& enum_suffix, const std::string& schema_name,
    uint32_t num_cols, const std::vector<string>& optional_cols_name) {
  auto conn = VERIFY_RESULT(cluster->ConnectToDB(namespace_name));

  if (enum_value) {
    if (schema_name != "public") {
      RETURN_NOT_OK(conn.ExecuteFormat("create schema $0;", schema_name));
    }
    RETURN_NOT_OK(conn.ExecuteFormat(
        "CREATE TYPE $0.$1$2 AS ENUM ('FIXED$3','PERCENTAGE$4');", schema_name,
        kEnumTypeName, enum_suffix, enum_suffix, enum_suffix));
  }

  std::string table_oid_string = "";
  if (table_oid > 0) {
    // Need to turn on session flag to allow for CREATE WITH table_oid.
    RETURN_NOT_OK(conn.Execute("set yb_enable_create_with_table_oid=true"));
    table_oid_string = Format("table_oid = $0,", table_oid);
  }

  if (!optional_cols_name.empty()) {
    std::stringstream columns_name;
    std::stringstream columns_value;
    string primary_key = add_primary_key ? "PRIMARY KEY" : "";
    string second_column_type =
        enum_value ? (schema_name + "." + "coupon_discount_type" + enum_suffix) : " int";
    columns_name << "( " << kKeyColumnName << " int " << primary_key << "," << kValueColumnName
                 << second_column_type;
    for (const auto& optional_col_name : optional_cols_name) {
      columns_name << " , " << optional_col_name << " int ";
    }
    columns_name << " )";
    columns_value << " )";
    RETURN_NOT_OK(conn.ExecuteFormat(
        "CREATE TABLE $0.$1 $2 WITH ($3colocated = $4) "
        "SPLIT INTO $5 TABLETS",
        schema_name, table_name + enum_suffix, columns_name.str(), table_oid_string, colocated,
        num_tablets));
  } else if (num_cols > 2) {
    std::stringstream statement_buff;
    statement_buff << "CREATE TABLE $0.$1(col1 int PRIMARY KEY, col2 int";
    std::string rem_statement(" ) WITH ($2colocated = $3) SPLIT INTO $4 TABLETS");
    for (uint32_t col_num = 3; col_num <= num_cols; ++col_num) {
      statement_buff << ", col" << col_num << " int";
    }
    std::string statement(statement_buff.str() + rem_statement);

    RETURN_NOT_OK(conn.ExecuteFormat(
        statement, schema_name, table_name, table_oid_string, colocated, num_tablets));
  } else if (colocated) {
    RETURN_NOT_OK(conn.ExecuteFormat(
        "CREATE TABLE $0.$1($2 int $3, $4 $5) WITH ($6colocated = $7) ", schema_name,
        table_name + enum_suffix, kKeyColumnName, (add_primary_key) ? "PRIMARY KEY" : "",
        kValueColumnName,
        enum_value ? (schema_name + "." + "coupon_discount_type" + enum_suffix) : "int",
        table_oid_string, colocated));
  } else {
    RETURN_NOT_OK(conn.ExecuteFormat(
        "CREATE TABLE $0.$1($2 int $3, $4 $5) SPLIT INTO $6 TABLETS", schema_name,
        table_name + enum_suffix, kKeyColumnName, (add_primary_key) ? "PRIMARY KEY" : "",
        kValueColumnName,
        enum_value ? (schema_name + "." + "coupon_discount_type" + enum_suffix) : "int",
        num_tablets));
  }
  return GetTable(cluster, namespace_name, table_name + enum_suffix);
}

Status CDCSDKTestBase::AddColumn(
    PostgresMiniCluster* cluster, const std::string& namespace_name, const std::string& table_name,
    const std::string& add_column_name, pgwrapper::PGConn *conn, const std::string& enum_suffix,
    const std::string& schema_name) {
  RETURN_NOT_OK(conn->ExecuteFormat(
      "ALTER TABLE $0.$1 ADD COLUMN $2 int", schema_name, table_name + enum_suffix,
      add_column_name));
  return Status::OK();
}

Status CDCSDKTestBase::DropColumn(
    PostgresMiniCluster* cluster, const std::string& namespace_name, const std::string& table_name,
    const std::string& column_name, pgwrapper::PGConn *conn, const std::string& enum_suffix,
    const std::string& schema_name) {
  RETURN_NOT_OK(conn->ExecuteFormat(
      "ALTER TABLE $0.$1 DROP COLUMN $2", schema_name, table_name + enum_suffix, column_name));

  return Status::OK();
}

Status CDCSDKTestBase::RenameColumn(
    PostgresMiniCluster* cluster, const std::string& namespace_name, const std::string& table_name,
    const std::string& old_column_name, const std::string& new_column_name,
    pgwrapper::PGConn *conn, const std::string& enum_suffix, const std::string& schema_name) {
  RETURN_NOT_OK(conn->ExecuteFormat(
      "ALTER TABLE $0.$1 RENAME COLUMN $2 TO $3", schema_name, table_name + enum_suffix,
      old_column_name, new_column_name));
  return Status::OK();
}

Result<std::string> CDCSDKTestBase::GetNamespaceId(const std::string& namespace_name) {
  master::GetNamespaceInfoResponsePB namespace_info_resp;

  RETURN_NOT_OK(
      test_client()->GetNamespaceInfo(namespace_name, YQL_DATABASE_PGSQL, &namespace_info_resp));

  // Return namespace_id.
  return namespace_info_resp.namespace_().id();
}

Result<std::string> CDCSDKTestBase::GetTableId(
    PostgresMiniCluster* cluster, const std::string& namespace_name, const std::string& table_name,
    bool verify_table_name, bool exclude_system_tables) {
  master::ListTablesRequestPB req;
  master::ListTablesResponsePB resp;

  req.set_name_filter(table_name);
  req.mutable_namespace_()->set_name(namespace_name);
  req.mutable_namespace_()->set_database_type(YQL_DATABASE_PGSQL);
  if (!exclude_system_tables) {
    req.set_exclude_system_tables(true);
    req.add_relation_type_filter(master::USER_TABLE_RELATION);
  }

  master::MasterDdlProxy master_proxy(
      &cluster->client_->proxy_cache(),
      VERIFY_RESULT(cluster->mini_cluster_->GetLeaderMasterBoundRpcAddr()));

  rpc::RpcController rpc;
  rpc.set_timeout(MonoDelta::FromSeconds(kRpcTimeout));
  RETURN_NOT_OK(master_proxy.ListTables(req, &resp, &rpc));
  if (resp.has_error()) {
    return STATUS(IllegalState, "Failed listing tables");
  }

  // Now need to find the table and return it.
  for (const auto& table : resp.tables()) {
    // If !verify_table_name, just return the first table.
    if (!verify_table_name ||
        (table.name() == table_name && table.namespace_().name() == namespace_name)) {
      return table.id();
    }
  }
  return STATUS_FORMAT(
      IllegalState, "Unable to find table id for $0 in $1", table_name, namespace_name);
}

// Initialize a CreateCDCStreamRequest to be used while creating a DB stream ID.
void CDCSDKTestBase::InitCreateStreamRequest(
    CreateCDCStreamRequestPB* create_req,
    const CDCCheckpointType& checkpoint_type,
    const CDCRecordType& record_type,
    const std::string& namespace_name,
    CDCSDKDynamicTablesOption dynamic_tables_option,
    const std::vector<TableId>& bound_table_ids) {
  create_req->set_namespace_name(namespace_name);
  create_req->set_checkpoint_type(checkpoint_type);
  create_req->set_record_type(record_type);
  create_req->set_record_format(CDCRecordFormat::PROTO);
  create_req->set_source_type(CDCSDK);
  create_req->mutable_cdcsdk_stream_create_options()->set_cdcsdk_dynamic_tables_option(
      dynamic_tables_option);
  if (!bound_table_ids.empty()) {
    auto* bound =
        create_req->mutable_cdcsdk_stream_create_options()->mutable_bound_table_ids();
    for (const auto& id : bound_table_ids) {
      bound->add_table_ids(id);
    }
  }
}

// This creates a DB stream on the database identified by `namespace_name`.
Result<xrepl::StreamId> CDCSDKTestBase::CreateDBStream(
    CDCCheckpointType checkpoint_type, CDCRecordType record_type, std::string namespace_name,
    CDCSDKDynamicTablesOption dynamic_tables_option) {
  CreateCDCStreamRequestPB req;
  CreateCDCStreamResponsePB resp;

  rpc::RpcController rpc;
  rpc.set_timeout(MonoDelta::FromMilliseconds(FLAGS_cdc_write_rpc_timeout_ms));

  InitCreateStreamRequest(
      &req, checkpoint_type, record_type, namespace_name, dynamic_tables_option);

  RETURN_NOT_OK(cdc_proxy_->CreateCDCStream(req, &resp, &rpc));
  if (resp.has_error()) {
    return StatusFromPB(resp.error().status());
  }

  return xrepl::StreamId::FromString(resp.db_stream_id());
}

Result<xrepl::StreamId> CDCSDKTestBase::CreateDBStreamWithReplicationSlot(
    CDCRecordType record_type) {
  auto slot_name = GenerateRandomReplicationSlotName();
  return CreateDBStreamWithReplicationSlot(slot_name, record_type);
}

Result<xrepl::StreamId> CDCSDKTestBase::CreateDBStreamWithReplicationSlot(
    const std::string& replication_slot_name,
    CDCRecordType record_type) {
  auto conn = VERIFY_RESULT(test_cluster_.ConnectToDB(test_namespace_name));
  RETURN_NOT_OK(conn.FetchFormat(
      "SELECT * FROM pg_create_logical_replication_slot('$0', 'pgoutput', false)",
      replication_slot_name));

  // Fetch the stream_id of the replication slot.
  auto stream_id = VERIFY_RESULT(conn.FetchRow<std::string>(Format(
      "select yb_stream_id from pg_replication_slots WHERE slot_name = '$0'",
      replication_slot_name)));
  return xrepl::StreamId::FromString(stream_id);
}

Result<xrepl::StreamId> CDCSDKTestBase::CreateConsistentSnapshotStreamWithReplicationSlot(
    const std::string& slot_name, CDCSDKSnapshotOption snapshot_option, bool verify_snapshot_name,
    std::string namespace_name, const std::string& output_plugin_name,
    const std::string& bound_publication_name) {
  auto repl_conn = VERIFY_RESULT(test_cluster_.ConnectToDBWithReplication(namespace_name));

  std::string snapshot_action;
  switch (snapshot_option) {
    case NOEXPORT_SNAPSHOT:
      snapshot_action = "nothing";
      break;
    case USE_SNAPSHOT:
      snapshot_action = "use";
      break;
    case EXPORT_SNAPSHOT:
      snapshot_action = "export";
      break;
  }
  std::string options = Format("SNAPSHOT '$0'", snapshot_action);
  if (!bound_publication_name.empty()) {
    options += Format(", yb_publication '$0'", bound_publication_name);
  }

  auto result = VERIFY_RESULT(repl_conn.FetchFormat(
      "CREATE_REPLICATION_SLOT $0 LOGICAL $1 ($2)", slot_name, output_plugin_name, options));
  auto snapshot_name =
      VERIFY_RESULT(pgwrapper::GetValue<std::optional<std::string>>(result.get(), 0, 2));
  LOG(INFO) << "Snapshot Name: " << (snapshot_name.has_value() ? *snapshot_name : "NULL");

  // Fetch the stream_id of the replication slot.
  auto stream_id = VERIFY_RESULT(repl_conn.FetchRow<std::string>(
      Format("SELECT yb_stream_id FROM pg_replication_slots WHERE slot_name = '$0'", slot_name)));
  auto xrepl_stream_id = VERIFY_RESULT(xrepl::StreamId::FromString(stream_id));

  if (verify_snapshot_name) {
    auto resp = VERIFY_RESULT(GetCDCStream(xrepl_stream_id));
    auto cstime = resp.stream().cdcsdk_consistent_snapshot_time();
    if (snapshot_option == NOEXPORT_SNAPSHOT) {
      SCHECK_EQ(snapshot_name.has_value(), false, InternalError, "Snapshot name is not NULL");
    } else if (snapshot_option == USE_SNAPSHOT) {
      SCHECK_EQ(
          *snapshot_name, std::to_string(cstime), InternalError,
          "Snapshot Name is not matching the consistent snapshot time");
    } else if (snapshot_option == EXPORT_SNAPSHOT) {
      SCHECK(snapshot_name.has_value(), InternalError, "Snapshot name is NULL for EXPORT_SNAPSHOT");
      SCHECK(!snapshot_name->empty(), InternalError, "Snapshot name is empty for EXPORT_SNAPSHOT");
    }
  }

  return xrepl_stream_id;
}

Result<xrepl::StreamId> CDCSDKTestBase::CreateConsistentSnapshotStreamWithReplicationSlot(
    CDCSDKSnapshotOption snapshot_option, bool verify_snapshot_name) {
  auto slot_name = GenerateRandomReplicationSlotName();
  return CreateConsistentSnapshotStreamWithReplicationSlot(
      slot_name, snapshot_option, verify_snapshot_name);
}

// This creates a Consistent Snapshot stream on the database identified by `namespace_name`.
Result<xrepl::StreamId> CDCSDKTestBase::CreateConsistentSnapshotStream(
    CDCSDKSnapshotOption snapshot_option,
    CDCCheckpointType checkpoint_type,
    CDCRecordType record_type,
    std::string namespace_name,
    const std::vector<TableId>& bound_table_ids) {
  CreateCDCStreamRequestPB req;
  CreateCDCStreamResponsePB resp;

  rpc::RpcController rpc;
  rpc.set_timeout(MonoDelta::FromMilliseconds(FLAGS_cdc_write_rpc_timeout_ms));

  InitCreateStreamRequest(
      &req, checkpoint_type, record_type, namespace_name,
      CDCSDKDynamicTablesOption::DYNAMIC_TABLES_ENABLED, bound_table_ids);
  req.set_cdcsdk_consistent_snapshot_option(snapshot_option);

  RETURN_NOT_OK(cdc_proxy_->CreateCDCStream(req, &resp, &rpc));
  if (resp.has_error()) {
    return StatusFromPB(resp.error().status());
  }

  // TODO(#20816): Sleep for 1 second - temporary till sync implementation of CreateCDCStream
  SleepFor(MonoDelta::FromSeconds(1));

  return xrepl::StreamId::FromString(resp.db_stream_id());
}

Result<xrepl::StreamId> CDCSDKTestBase::CreateDBStreamBasedOnCheckpointType(
    CDCCheckpointType checkpoint_type) {
  return checkpoint_type == CDCCheckpointType::EXPLICIT ? CreateConsistentSnapshotStream()
                                                        : CreateDBStream(IMPLICIT);
}

Result<master::GetCDCStreamResponsePB> CDCSDKTestBase::GetCDCStream(
    const xrepl::StreamId& db_stream_id) {
  master::GetCDCStreamRequestPB get_req;
  master::GetCDCStreamResponsePB get_resp;
  get_req.set_stream_id(db_stream_id.ToString());

  rpc::RpcController get_rpc;
  get_rpc.set_timeout(MonoDelta::FromMilliseconds(FLAGS_cdc_write_rpc_timeout_ms));

  master::MasterReplicationProxy master_proxy_(
      &test_client()->proxy_cache(),
      VERIFY_RESULT(test_cluster_.mini_cluster_->GetLeaderMasterBoundRpcAddr()));

  RETURN_NOT_OK(master_proxy_.GetCDCStream(get_req, &get_resp, &get_rpc));
  return get_resp;
}

Result<master::ListCDCStreamsResponsePB> CDCSDKTestBase::ListDBStreams() {
  auto ns_id = VERIFY_RESULT(GetNamespaceId(test_namespace_name));

  master::ListCDCStreamsRequestPB req;
  master::ListCDCStreamsResponsePB resp;

  req.set_namespace_id(ns_id);

  master::MasterReplicationProxy master_proxy(
      &test_cluster_.client_->proxy_cache(),
      VERIFY_RESULT(test_cluster_.mini_cluster_->GetLeaderMasterBoundRpcAddr()));

  rpc::RpcController rpc;
  rpc.set_timeout(MonoDelta::FromSeconds(kRpcTimeout));
  RETURN_NOT_OK(master_proxy.ListCDCStreams(req, &resp, &rpc));
  if (resp.has_error()) {
    return STATUS(IllegalState, "Failed listing CDC streams");
  }

  return resp;
}

// Helper method to convert a hybrid time value to a timestamp string with
// a UTC timezone (indicated by +00 at the end).
Result<std::string> CDCSDKTestBase::HybridTimeToReadableString(uint64_t hybrid_time) {
  uint64_t micros_since_epoch = hybrid_time >> 12;
  time_t unix_time = static_cast<time_t>(micros_since_epoch / 1'000'000);
  uint64_t microseconds = micros_since_epoch % 1'000'000;
  char buf[64];
  struct tm tm_info;
  if (gmtime_r(&unix_time, &tm_info) == nullptr) {
    return "Invalid time";
  }
  strftime(buf, sizeof(buf), "%Y-%m-%d %H:%M:%S", &tm_info);
  return Format("$0.$1+00", buf, ZeroPadded(microseconds, 6));
}

Result<GetChangesResponsePB> CDCSDKTestBase::GetChangesFromMaster(
    const xrepl::StreamId& stream_id, const CDCSDKCheckpointPB* explicit_checkpoint) {
  GetChangesRequestPB change_req;
  GetChangesResponsePB change_resp;
  change_req.set_stream_id(stream_id.ToString());
  change_req.set_tablet_id(master::kSysCatalogTabletId);
  change_req.set_wal_segment_index(0);
  change_req.set_safe_hybrid_time(-1);
  change_req.set_cdcsdk_request_source(CDCSDKRequestSource::WALSENDER);

  rpc::RpcController change_rpc;
  change_rpc.set_timeout(MonoDelta::FromMilliseconds(FLAGS_cdc_write_rpc_timeout_ms));

  if (explicit_checkpoint != nullptr) {
    change_req.mutable_explicit_cdc_sdk_checkpoint()->set_term(explicit_checkpoint->term());
    change_req.mutable_explicit_cdc_sdk_checkpoint()->set_index(explicit_checkpoint->index());
    change_req.mutable_explicit_cdc_sdk_checkpoint()->set_key(explicit_checkpoint->key());
    change_req.mutable_explicit_cdc_sdk_checkpoint()->set_write_id(explicit_checkpoint->write_id());
    change_req.mutable_explicit_cdc_sdk_checkpoint()->set_snapshot_time(
        explicit_checkpoint->snapshot_time());
  }

  // Create CDC service proxy to master.
  CDCServiceProxy master_proxy(
      &test_client()->proxy_cache(),
      VERIFY_RESULT(test_cluster_.mini_cluster_->GetLeaderMasterBoundRpcAddr()));

  RETURN_NOT_OK(master_proxy.GetChanges(change_req, &change_resp, &change_rpc));
  return change_resp;
}

Result<GetChangesResponsePB> CDCSDKTestBase::GetChangesFromMasterUntilRecordCount(
    const xrepl::StreamId& stream_id, int expected_records,
    const CDCSDKCheckpointPB* explicit_checkpoint, MonoDelta timeout) {
  GetChangesResponsePB change_resp;
  RETURN_NOT_OK(WaitFor(
      [&]() -> Result<bool> {
        change_resp = VERIFY_RESULT(GetChangesFromMaster(stream_id, explicit_checkpoint));
        if (change_resp.has_error()) {
          return StatusFromPB(change_resp.error().status());
        }
        return change_resp.cdc_sdk_proto_records_size() >= expected_records;
      },
      timeout, Format("Waiting for $0 records from sys catalog tablet", expected_records)));
  return change_resp;
}

}  // namespace cdc
}  // namespace yb
