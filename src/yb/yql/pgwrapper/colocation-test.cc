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

#include <array>
#include <atomic>

#include "yb/client/yb_table_name.h"
#include "yb/common/pgsql_error.h"
#include "yb/common/wire_protocol.h"
#include "yb/master/catalog_entity_info.pb.h"
#include "yb/master/master_client.pb.h"
#include "yb/master/master_ddl.pb.h"
#include "yb/master/master_ddl.proxy.h"
#include "yb/util/backoff_waiter.h"
#include "yb/util/env.h"
#include "yb/util/scope_exit.h"
#include "yb/util/status_format.h"
#include "yb/util/test_macros.h"
#include "yb/util/test_thread_holder.h"
#include "yb/util/test_util.h"
#include "yb/yql/pgwrapper/libpq_test_base.h"
#include "yb/yql/pgwrapper/libpq_utils.h"
#include "yb/yql/pgwrapper/pg_test_utils.h"

namespace yb {
namespace pgwrapper {

// Tests that exercise functionality specific to the colocation feature.

class ColocatedDBTest : public LibPqTestBase {
 protected:
  int GetNumMasters() const override { return 3; }
  Result<PGConn> CreateColocatedDB(std::string db_name) {
    PGConn conn = VERIFY_RESULT(ConnectToDB("yugabyte"));
    RETURN_NOT_OK(conn.ExecuteFormat("CREATE DATABASE $0 WITH COLOCATION = true", db_name));
    return ConnectToDB(db_name);
  }

  Result<master::ListTablesResponsePB_TableInfo> GetTableFromMasterLeader(
      const std::string& db_name, const std::string& table_name) {
    master::ListTablesRequestPB req;
    master::ListTablesResponsePB resp;
    req.mutable_namespace_()->set_name(db_name);
    req.mutable_namespace_()->set_database_type(YQL_DATABASE_PGSQL);
    req.set_include_not_running(true);
    auto proxy = cluster_->GetLeaderMasterProxy<master::MasterDdlProxy>();
    rpc::RpcController controller;
    controller.set_timeout(MonoDelta::FromSeconds(10 * kTimeMultiplier));
    RETURN_NOT_OK(proxy.ListTables(req, &resp, &controller));
    if (resp.has_error()) {
      return StatusFromPB(resp.error().status());
    }
    for (const auto& table : resp.tables()) {
      if (table.name() == table_name) {
        return table;
      }
    }
    return STATUS_FORMAT(NotFound, "Table $0 not found in $1", table_name, db_name);
  }

  // A failed lookup counts as false, so that it can be polled across a master leader change.
  bool TableHasState(
      const std::string& db_name, const std::string& table_name,
      master::SysTablesEntryPB::State state) {
    auto table = GetTableFromMasterLeader(db_name, table_name);
    return table.ok() && table->state() == state;
  }
};

class ColocatedTablesWithTablespacesTest : public ColocatedDBTest {
 public:
  void SetUp() override {
    ColocatedDBTest::SetUp();

    ASSERT_OK(cluster_->AddTabletServer(ExternalMiniClusterOptions::kDefaultStartCqlProxy,
    {"--placement_cloud=cloud1", "--placement_region=datacenter1", "--placement_zone=rack2"}));

    ASSERT_OK(cluster_->AddTabletServer(ExternalMiniClusterOptions::kDefaultStartCqlProxy,
    {"--placement_cloud=cloud1", "--placement_region=datacenter1", "--placement_zone=rack3"}));

    ASSERT_OK(MiniClusterTestWithClient<ExternalMiniCluster>::CreateClient());
  }

  void UpdateMiniClusterOptions(ExternalMiniClusterOptions* options) override {
    ColocatedDBTest::UpdateMiniClusterOptions(options);
    // AssertLocation checks the exact replica set of a tablet right after DDL. The load balancer
    // relocates tablets within the placement allowed by the tablespace to even out per-tserver
    // tablet counts, and such a move adds the new replica before dropping the old one, so the
    // tablet is transiently over-replicated. Quiesce it to make the placement observable.
    options->extra_master_flags.emplace_back("--enable_load_balancing=false");
  }

  Result<client::YBTableName> GetTable(
      const std::string& namespace_name, const std::string& table_name) {
    master::ListTablesRequestPB req;
    master::ListTablesResponsePB resp;

    req.set_name_filter(table_name);
    req.mutable_namespace_()->set_name(namespace_name);
    req.mutable_namespace_()->set_database_type(YQL_DATABASE_PGSQL);
    req.set_exclude_system_tables(true);
    req.add_relation_type_filter(master::USER_TABLE_RELATION);
    req.add_relation_type_filter(master::INDEX_TABLE_RELATION);

    master::MasterDdlProxy master_proxy(
        &client_->proxy_cache(), VERIFY_RESULT(cluster_->GetLeaderMasterBoundRpcAddr()));

    rpc::RpcController rpc;
    rpc.set_timeout(MonoDelta::FromSeconds(kRpcTimeout));
    RETURN_NOT_OK(master_proxy.ListTables(req, &resp, &rpc));
    if (resp.has_error()) {
      return STATUS(IllegalState, "Failed listing tables");
    }

    for (const auto& table : resp.tables()) {
      if ((table.name() == table_name && table.namespace_().name() == namespace_name)) {
        client::YBTableName yb_table;
        yb_table.set_table_id(table.id());
        yb_table.set_namespace_id(table.namespace_().id());
        return yb_table;
      }
    }

    return STATUS_FORMAT(
        IllegalState, "Unable to find table $0 in namespace $1", table_name, namespace_name);
  }

  void CreateTablespacesWithOneReplica(PGConn* conn, const std::string& tablespaceName, int zone) {
    const std::string placement_info = R"#(
      '{
        "num_replicas" : 1,
        "placement_blocks": [
          {
            "cloud"            : "cloud1",
            "region"           : "datacenter1",
            "zone"             : "rack$0",
            "min_num_replicas" : 1
          }
        ]
      }'
    )#";

    ASSERT_OK(conn->ExecuteFormat(
        "CREATE TABLESPACE $0 WITH (replica_placement=$1);", tablespaceName,
        Format(placement_info, zone)));
  }

  void CreateTablespacesWithThreeReplicas(PGConn* conn, const std::string& tablespaceName) {
    const std::string placement_info = R"#(
      '{
        "num_replicas" : 3,
        "placement_blocks": [
          {
            "cloud"            : "cloud1",
            "region"           : "datacenter1",
            "zone"             : "rack1",
            "min_num_replicas" : 1
          },
          {
            "cloud"            : "cloud1",
            "region"           : "datacenter1",
            "zone"             : "rack2",
            "min_num_replicas" : 1
          },
          {
            "cloud"            : "cloud1",
            "region"           : "datacenter1",
            "zone"             : "rack3",
            "min_num_replicas" : 1
          }
        ]
      }'
    )#";

    ASSERT_OK(conn->ExecuteFormat(
        "CREATE TABLESPACE $0 WITH (replica_placement=$1);", tablespaceName, placement_info));
  }

  void AssertLocation(
      const std::string& tableName,
      const std::string& databaseName,
      std::vector<std::string>&
          exp_locations) {
    std::sort(exp_locations.begin(), exp_locations.end());

    google::protobuf::RepeatedPtrField<master::TabletLocationsPB> tablets_1;
    ASSERT_OK(client_->GetTablets(ASSERT_RESULT(GetTable(databaseName, tableName)), 0,
                              &tablets_1, nullptr));
    ASSERT_EQ(tablets_1.size(), 1);

    std::vector<std::string> locations;
    for (const auto& replica : tablets_1[0].replicas()) {
      const auto cloud_info = replica.ts_info().cloud_info();
      locations.push_back(
          cloud_info.placement_cloud() + "." + cloud_info.placement_region() + "." +
          cloud_info.placement_zone());
    }

    std::sort(locations.begin(), locations.end());
    ASSERT_EQ(locations, exp_locations);
  }

  void AssertSameTablet(
      const std::vector<std::string>& tableNames, const std::string& databaseName) {
    ASSERT_GT(tableNames.size(), 1);

    google::protobuf::RepeatedPtrField<master::TabletLocationsPB> tablets_1;
    ASSERT_OK(client_->GetTablets(
        ASSERT_RESULT(GetTable(databaseName, tableNames[0])), 0, &tablets_1, nullptr));
    ASSERT_EQ(tablets_1.size(), 1);

    std::string exp_tablet_id = tablets_1[0].tablet_id();

    for (const auto& tableName : tableNames) {
      google::protobuf::RepeatedPtrField<master::TabletLocationsPB> tablets_1;
      ASSERT_OK(client_->GetTablets(
          ASSERT_RESULT(GetTable(databaseName, tableName)), 0, &tablets_1, nullptr));
      ASSERT_EQ(tablets_1.size(), 1);
      ASSERT_EQ(tablets_1[0].tablet_id(), exp_tablet_id);
    }
  }

 protected:
  int GetNumTabletServers() const override { return 3; };
  std::vector<std::string> placement_rack1 = {"cloud1.datacenter1.rack1"};
  std::vector<std::string> placement_rack2 = {"cloud1.datacenter1.rack2"};
  std::vector<std::string> placement_rack3 = {"cloud1.datacenter1.rack3"};
  std::vector<std::string> placement_with_three_replicas =
  {"cloud1.datacenter1.rack1", "cloud1.datacenter1.rack2", "cloud1.datacenter1.rack3"};

 private:
  int kRpcTimeout = 120;
};

TEST_F(ColocatedDBTest, TestMasterToTServerRetryAddTableToTablet) {
  auto conn = ASSERT_RESULT(CreateColocatedDB("test_db"));

  ASSERT_OK(cluster_->SetFlagOnMasters("TEST_duplicate_addtabletotablet_request", "true"));
  ASSERT_OK(conn.Execute("CREATE TABLE test_tbl1 (key INT PRIMARY KEY, value TEXT)"));
}

TEST_F(ColocatedTablesWithTablespacesTest, ColocatedTablespaceTest) {
  auto conn = ASSERT_RESULT(CreateColocatedDB("colodb"));
  CreateTablespacesWithOneReplica(&conn, "tsp1", 1);
  CreateTablespacesWithOneReplica(&conn, "tsp2", 2);
  CreateTablespacesWithOneReplica(&conn, "tsp3", 3);

  ASSERT_OK(conn.Execute("CREATE TABLE t1 (key INT PRIMARY KEY, value TEXT) TABLESPACE tsp1"));
  ASSERT_OK(conn.Execute("CREATE TABLE t2 (key INT PRIMARY KEY, value TEXT) TABLESPACE tsp2"));
  ASSERT_OK(conn.Execute("CREATE TABLE t3 (key INT PRIMARY KEY, value TEXT) TABLESPACE tsp1"));
  ASSERT_OK(conn.Execute("CREATE TABLE t4 (key INT PRIMARY KEY, value TEXT) TABLESPACE tsp3"));
  ASSERT_OK(conn.Execute("CREATE TABLE t5 (key INT PRIMARY KEY, value TEXT) TABLESPACE tsp2"));

  AssertLocation("t1", "colodb", placement_rack1);
  AssertLocation("t2", "colodb", placement_rack2);
  AssertLocation("t3", "colodb", placement_rack1);
  AssertLocation("t4", "colodb", placement_rack3);
  AssertLocation("t5", "colodb", placement_rack2);

  AssertSameTablet({"t1", "t3"}, "colodb");
  AssertSameTablet({"t2", "t5"}, "colodb");

  CreateTablespacesWithThreeReplicas(&conn, "tsp4");
  ASSERT_OK(conn.Execute("CREATE TABLE t6 (key INT PRIMARY KEY, value TEXT) TABLESPACE tsp4"));
  AssertLocation("t6", "colodb", placement_with_three_replicas);
}

// A colocated table in a non-default tablespace lives on that tablespace's parent
// tablet, not the database default. Each parent reports its own leader size.
TEST_F(ColocatedTablesWithTablespacesTest, ColocatedTablespaceParentSize) {
  auto conn = ASSERT_RESULT(CreateColocatedDB("colodb"));
  CreateTablespacesWithOneReplica(&conn, "tsp1", 1);
  CreateTablespacesWithOneReplica(&conn, "tsp2", 2);

  ASSERT_OK(conn.Execute("CREATE TABLE t1 (key INT PRIMARY KEY, value TEXT) TABLESPACE tsp1"));
  ASSERT_OK(conn.Execute("CREATE TABLE t2 (key INT PRIMARY KEY, value TEXT) TABLESPACE tsp2"));
  ASSERT_OK(conn.Execute("CREATE TABLE t3 (key INT PRIMARY KEY, value TEXT)"));

  ASSERT_OK(conn.Execute(
      "INSERT INTO t1 SELECT i, 'v' FROM generate_series(1, 1000) AS i"));
  ASSERT_OK(conn.Execute(
      "INSERT INTO t2 SELECT i, 'v' FROM generate_series(1, 1000) AS i"));
  ASSERT_OK(conn.Execute(
      "INSERT INTO t3 SELECT i, 'v' FROM generate_series(1, 1000) AS i"));

  ASSERT_EQ(ASSERT_RESULT(conn.FetchRow<int64_t>(
      "SELECT count(DISTINCT tablegroup_oid) FROM ("
      "  SELECT tablegroup_oid FROM yb_table_properties('t1'::regclass)"
      "  UNION ALL"
      "  SELECT tablegroup_oid FROM yb_table_properties('t2'::regclass)"
      "  UNION ALL"
      "  SELECT tablegroup_oid FROM yb_table_properties('t3'::regclass)) s")), 3);

  ASSERT_TRUE(ASSERT_RESULT(conn.FetchRow<bool>(
      "SELECT pg_table_size('t1'::regclass) IS NULL"
      "   AND pg_table_size('t2'::regclass) IS NULL"
      "   AND pg_table_size('t3'::regclass) IS NULL")));

  // Drive info is cached from tserver heartbeats. yb_tablegroup_size and the
  // view are separate RPCs, so a heartbeat can land between them. Retry until
  // every tablegroup size is positive and the sums match.
  ASSERT_OK(WaitFor([&]() -> Result<bool> {
    return conn.FetchRow<bool>(
        "SELECT COALESCE("
        "  count(*) = 3 AND bool_and(sz > 0) AND sum(sz) = min(parent_bytes),"
        "  false) "
        "FROM ("
        "  SELECT yb_tablegroup_size(g.oid) AS sz, parents.nbytes AS parent_bytes "
        "  FROM pg_yb_tablegroup g "
        "  CROSS JOIN ("
        "    SELECT COALESCE(sum((tablet_attrs->>'total_bytes')::bigint), 0) AS nbytes, "
        "           count(*) AS nparents "
        "    FROM yb_tablet_metadata "
        "    WHERE db_name = current_database() "
        "      AND relname LIKE '%.colocation.parent.tablename' "
        "      AND tablet_attrs IS NOT NULL"
        "  ) parents "
        "  WHERE parents.nparents = 3"
        ") s");
  }, MonoDelta::FromSeconds(60),
     "Wait for tablespace colocation parent sizes to match yb_tablegroup_size"));
}

TEST_F(ColocatedTablesWithTablespacesTest, ColocatedIndexWithTablespaceTest) {
  auto conn = ASSERT_RESULT(CreateColocatedDB("colodb"));
  CreateTablespacesWithOneReplica(&conn, "tsp1", 1);
  CreateTablespacesWithOneReplica(&conn, "tsp2", 2);
  CreateTablespacesWithOneReplica(&conn, "tsp3", 3);

  ASSERT_OK(conn.Execute("CREATE TABLE t1 (a INT, b INT, c INT) TABLESPACE tsp1;"));
  ASSERT_OK(conn.Execute("CREATE TABLE t2(a INT, b INT, c INT)"));
  ASSERT_OK(conn.Execute("CREATE INDEX i1 on t1(a) TABLESPACE tsp2;"));
  ASSERT_OK(conn.Execute("CREATE INDEX i2 on t1(b) TABLESPACE tsp3;"));
  ASSERT_OK(conn.Execute("CREATE INDEX i3 on t1(c)"));

  AssertSameTablet({"i3", "t2"}, "colodb");

  AssertLocation("t1", "colodb", placement_rack1);
  AssertLocation("i1", "colodb", placement_rack2);
  AssertLocation("i2", "colodb", placement_rack3);
}

// The default tablegroup / parent colocated table / colocated tablet of a colocated database is
// created lazily when the first table that is stored in it is created. When creating tables in
// other tablespaces, even within a colocated database, they should not trigger default colocated
// tablet creation because they will be placed on a different tablet, not the default tablet. This
// test ensures the default colocated tablet is not created when creating a vector index on a table
// in an alternate tablespace inside a colocated database.
//
// This is important because an empty, default colocated tablet in a colocated database can break
// restores of that database.
TEST_F(ColocatedTablesWithTablespacesTest, ColocatedVectorIndexWithTablespaceTest) {
  auto conn = ASSERT_RESULT(CreateColocatedDB("colodb"));
  CreateTablespacesWithOneReplica(&conn, "tsp1", 1);

  ASSERT_OK(conn.Execute("CREATE EXTENSION vector"));

  // Colocated table in a non-default tablespace -> colocation_<tsp1_oid> tablegroup.
  ASSERT_OK(conn.Execute(
      "CREATE TABLE t1 (id INT PRIMARY KEY, embedding vector(3)) TABLESPACE tsp1"));
  // Vector index without an explicit TABLESPACE clause: it must inherit t1's
  // tablegroup rather than falling back to the default tablegroup.
  ASSERT_OK(conn.Execute(
      "CREATE INDEX vidx ON t1 USING ybhnsw (embedding vector_l2_ops)"));

  auto get_tablegroup_name = [](PGConn& conn, std::string_view table_name) -> Result<std::string> {
    return conn.FetchRow<std::string>(Format(
        "SELECT grpname FROM pg_yb_tablegroup WHERE oid = "
        "(SELECT tablegroup_oid FROM yb_table_properties('$0'::regclass))",
        table_name));
  };
  auto t1_tablegroup = ASSERT_RESULT(get_tablegroup_name(conn, "t1"));
  auto vidx_tablegroup = ASSERT_RESULT(get_tablegroup_name(conn, "vidx"));

  // The indexed table is in a tablespace-derived tablegroup.
  ASSERT_TRUE(t1_tablegroup.starts_with("colocation_")) << t1_tablegroup;
  // The vector index shares the indexed table's tablegroup, and is not
  // placed in the default tablegroup.
  ASSERT_EQ(vidx_tablegroup, t1_tablegroup);

  // No spurious empty default colocation tablegroup was created by the vector
  // index: t1's tablegroup is the only one.
  ASSERT_EQ(ASSERT_RESULT(conn.FetchRow<int64_t>("SELECT count(*) FROM pg_yb_tablegroup")), 1);
}

TEST_F(ColocatedTablesWithTablespacesTest, ColocatedPartitionedTableWithTablespaceTest) {
  auto conn = ASSERT_RESULT(CreateColocatedDB("colodb"));
  CreateTablespacesWithOneReplica(&conn, "tsp1", 1);
  CreateTablespacesWithOneReplica(&conn, "tsp2", 2);

  ASSERT_OK(
      conn.Execute("CREATE TABLE t1 (a INT PRIMARY KEY, b INT, c INT) PARTITION BY RANGE(a)"));
  ASSERT_OK(
      conn.Execute("CREATE TABLE p1 PARTITION OF t1 FOR VALUES FROM (1) TO (10) TABLESPACE tsp1;"));
  ASSERT_OK(conn.Execute(
      "CREATE TABLE p2 PARTITION OF t1 FOR VALUES FROM (11) TO (20) TABLESPACE tsp2;"));

  AssertLocation("p1", "colodb", placement_rack1);
  AssertLocation("p2", "colodb", placement_rack2);
}

// Colocated + tablespaces feature on; no geo placement setup needed.
class ImplicitTablegroupOidTest : public ColocatedDBTest {
  void UpdateMiniClusterOptions(ExternalMiniClusterOptions* options) override {
    ColocatedDBTest::UpdateMiniClusterOptions(options);
    options->extra_master_flags.push_back(
        "--ysql_yb_enable_colocated_tables_with_tablespaces=true");
    options->extra_tserver_flags.push_back(
        "--ysql_yb_enable_colocated_tables_with_tablespaces=true");
  }
};

// Exercise YbResolveNextTablegroup via yb_binary_restore + set_next_*.
TEST_F(ImplicitTablegroupOidTest, ImplicitTablegroupOidPreserve) {
  constexpr auto kDbName = "implicit_tg_db";
  constexpr uint32_t kRestoreOid = 22001;
  constexpr uint32_t kDefaultOid = 22002;

  auto conn = ASSERT_RESULT(CreateColocatedDB(kDbName));
  // YbResolveNextTablegroup (colocation_restore_* / preserved OID) runs only under
  // yb_binary_restore or IsBinaryUpgrade; this unit test uses the backup-restore path.
  ASSERT_OK(conn.Execute("SET yb_binary_restore = true"));

  // Under yb_binary_restore, CREATE TABLE consumes next pg_type + array OIDs
  // (yb_ignore_pg_class_oids defaults to true, so heap/index OIDs are optional).
  uint32_t next_type_oid = 23000;
  auto set_next_table_type_oids = [&]() -> Status {
    RETURN_NOT_OK(conn.FetchFormat(
        "SELECT binary_upgrade_set_next_pg_type_oid($0)", next_type_oid++));
    RETURN_NOT_OK(conn.FetchFormat(
        "SELECT binary_upgrade_set_next_array_pg_type_oid($0)", next_type_oid++));
    return Status::OK();
  };

  auto grpname = [&conn](const std::string& rel) -> Result<std::string> {
    return conn.FetchRow<std::string>(Format(
        "SELECT grpname FROM pg_yb_tablegroup WHERE oid = "
        "(SELECT tablegroup_oid FROM yb_table_properties('$0'::regclass))",
        rel));
  };
  auto grpoid = [&conn](const std::string& rel) -> Result<PgOid> {
    return conn.FetchRow<PGOid>(
        Format("SELECT tablegroup_oid FROM yb_table_properties('$0'::regclass)", rel));
  };

  // No tablespace + set_next(N) non-default -> colocation_restore_N.
  ASSERT_OK(conn.FetchFormat("SELECT binary_upgrade_set_next_tablegroup_oid($0)", kRestoreOid));
  ASSERT_OK(set_next_table_type_oids());
  ASSERT_OK(conn.Execute("CREATE TABLE t1 (k int PRIMARY KEY, v int)"));
  ASSERT_EQ(ASSERT_RESULT(grpname("t1")), Format("colocation_restore_$0", kRestoreOid));
  ASSERT_EQ(ASSERT_RESULT(grpoid("t1")), kRestoreOid);

  // Group N already exists -> reuse.
  ASSERT_OK(conn.FetchFormat("SELECT binary_upgrade_set_next_tablegroup_oid($0)", kRestoreOid));
  ASSERT_OK(set_next_table_type_oids());
  ASSERT_OK(conn.Execute("CREATE TABLE t1b (k int PRIMARY KEY)"));
  ASSERT_EQ(ASSERT_RESULT(grpoid("t1b")), kRestoreOid);

  // CREATE INDEX + set_next -> same group.
  ASSERT_OK(conn.FetchFormat("SELECT binary_upgrade_set_next_tablegroup_oid($0)", kRestoreOid));
  ASSERT_OK(conn.Execute("CREATE INDEX t1_v_idx ON t1 (v)"));
  ASSERT_EQ(ASSERT_RESULT(grpoid("t1_v_idx")), kRestoreOid);

  // Index without set_next, parent in colocation_restore_* -> follows parent.
  ASSERT_OK(conn.Execute("CREATE INDEX t1_k_idx ON t1 (k)"));
  ASSERT_EQ(ASSERT_RESULT(grpoid("t1_k_idx")), kRestoreOid);

  // set_next + default(true) -> default with OID N.
  ASSERT_OK(conn.FetchFormat("SELECT binary_upgrade_set_next_tablegroup_oid($0)", kDefaultOid));
  ASSERT_OK(conn.Fetch("SELECT binary_upgrade_set_next_tablegroup_default(true)"));
  ASSERT_OK(set_next_table_type_oids());
  ASSERT_OK(conn.Execute("CREATE TABLE t_def (k int PRIMARY KEY)"));
  ASSERT_EQ(ASSERT_RESULT(grpname("t_def")), "default");
  ASSERT_EQ(ASSERT_RESULT(grpoid("t_def")), kDefaultOid);

  // Tablespace set -> colocation_<ts> (not restore name).
  ASSERT_OK(conn.Execute("CREATE TABLESPACE tsp_implicit LOCATION '/dne_implicit_tg'"));
  ASSERT_OK(set_next_table_type_oids());
  ASSERT_OK(conn.Execute("CREATE TABLE t_ts (k int PRIMARY KEY) TABLESPACE tsp_implicit"));
  auto ts_grp = ASSERT_RESULT(grpname("t_ts"));
  ASSERT_TRUE(ts_grp.starts_with("colocation_")) << ts_grp;
  ASSERT_FALSE(ts_grp.starts_with("colocation_restore_")) << ts_grp;

  // No set_next / backup-restore off -> default fallthrough.
  ASSERT_OK(conn.Execute("SET yb_binary_restore = false"));
  ASSERT_OK(conn.Execute("CREATE TABLE t_plain (k int PRIMARY KEY)"));
  ASSERT_EQ(ASSERT_RESULT(grpname("t_plain")), "default");
  ASSERT_EQ(ASSERT_RESULT(grpoid("t_plain")), kDefaultOid);
}

// Partition UNIQUE dump/restore for both pg_dump shapes, with the leaf in colocation_<ts>
// and the unique index in default:
// 1) ONLY-leaf UNIQUE -> CREATE UNIQUE INDEX WITH (colocation_id=...) + USING INDEX
// 2) UNIQUE on partitioned parent -> leaf child has parentidx; set_next_tablegroup_oid
//    (+ default) and set_next_colocation_id, no CREATE UNIQUE INDEX
TEST_F(ImplicitTablegroupOidTest, PartitionUniquePreservesTablegroupOid) {
  constexpr auto kDbName = "part_uniq_tg_db";
  constexpr auto kLeafOnlyIdx = "parent_p1_b_key";
  auto conn = ASSERT_RESULT(CreateColocatedDB(kDbName));

  ASSERT_OK(conn.Execute("CREATE TABLESPACE tsp_part LOCATION '/dne_part_uniq_tg'"));
  ASSERT_OK(conn.Execute(
      "CREATE TABLE parent (a int, b int) PARTITION BY RANGE (a)"));
  ASSERT_OK(conn.Execute(
      "CREATE TABLE parent_p1 PARTITION OF parent FOR VALUES FROM (0) TO (100) "
      "TABLESPACE tsp_part"));
  ASSERT_OK(conn.Execute(
      "ALTER TABLE ONLY parent_p1 ADD CONSTRAINT parent_p1_b_key UNIQUE (b)"));
  // Partition key must be included in a UNIQUE on the partitioned parent.
  ASSERT_OK(conn.Execute(
      "ALTER TABLE parent ADD CONSTRAINT parent_ab_key UNIQUE (a, b)"));

  const auto part_grp = ASSERT_RESULT(conn.FetchRow<std::string>(
      "SELECT grpname FROM pg_yb_tablegroup WHERE oid = "
      "(SELECT tablegroup_oid FROM yb_table_properties('parent_p1'::regclass))"));
  ASSERT_TRUE(part_grp.starts_with("colocation_")) << part_grp;
  ASSERT_FALSE(part_grp.starts_with("colocation_restore_")) << part_grp;

  const auto parent_child_idx = ASSERT_RESULT(conn.FetchRow<std::string>(
      "SELECT c.relname FROM pg_class c "
      "JOIN pg_index i ON i.indexrelid = c.oid "
      "JOIN pg_constraint con ON con.conindid = c.oid "
      "WHERE i.indrelid = 'parent_p1'::regclass AND con.contype = 'u' "
      "AND c.relname <> 'parent_p1_b_key'"));

  auto idx_props = [&conn](const std::string& idx) -> Result<std::pair<PgOid, PgOid>> {
    const auto tg = VERIFY_RESULT(conn.FetchRow<PGOid>(
        Format("SELECT tablegroup_oid FROM yb_table_properties('$0'::regclass)", idx)));
    const auto colo = VERIFY_RESULT(conn.FetchRow<PGOid>(
        Format("SELECT colocation_id FROM yb_table_properties('$0'::regclass)", idx)));
    return std::make_pair(tg, colo);
  };
  auto expect_default_group = [&conn](const std::string& idx) {
    ASSERT_EQ(ASSERT_RESULT(conn.FetchRow<std::string>(Format(
        "SELECT grpname FROM pg_yb_tablegroup WHERE oid = "
        "(SELECT tablegroup_oid FROM yb_table_properties('$0'::regclass))",
        idx))),
              "default");
  };

  expect_default_group(kLeafOnlyIdx);
  expect_default_group(parent_child_idx);

  const auto leaf_props = ASSERT_RESULT(idx_props(kLeafOnlyIdx));
  const auto child_props = ASSERT_RESULT(idx_props(parent_child_idx));
  const auto leaf_tg_oid = leaf_props.first;
  const auto leaf_colo_id = leaf_props.second;
  const auto child_tg_oid = child_props.first;
  const auto child_colo_id = child_props.second;
  const auto part_tg_oid = ASSERT_RESULT(conn.FetchRow<PGOid>(
      "SELECT tablegroup_oid FROM yb_table_properties('parent_p1'::regclass)"));
  ASSERT_NE(leaf_tg_oid, part_tg_oid);
  ASSERT_NE(child_tg_oid, part_tg_oid);

  {
    const auto dump_file = GetTestPath("part_uniq_tg_db.sql");
    const auto hostport = cluster_->ysql_hostport(0);
    const auto cmd = Format(
        "$0 --include-yb-metadata --schema-only --dbname=$1 --file=$2 -h $3 -p $4",
        GetPgToolPath("ysql_dump"), kDbName, dump_file, hostport.host(), hostport.port());
    LOG(INFO) << "Running dump: " << cmd;
    ASSERT_EQ(system(cmd.c_str()), 0);

    faststring dump_bytes;
    ASSERT_OK(ReadFileToString(Env::Default(), dump_file, &dump_bytes));
    const auto dump = dump_bytes.ToString();

    auto section_before = [&](const std::string& name_marker,
                              const std::string& constraint_marker) -> Result<std::string> {
      const auto constraint_pos = dump.find(constraint_marker);
      if (constraint_pos == std::string::npos) {
        return STATUS_FORMAT(NotFound, "missing constraint marker in dump:\n$0", dump);
      }
      const auto section_pos = dump.rfind(name_marker, constraint_pos);
      if (section_pos == std::string::npos) {
        return STATUS_FORMAT(NotFound, "missing section marker in dump:\n$0", dump);
      }
      return dump.substr(section_pos, constraint_pos - section_pos);
    };

    // ONLY-leaf: tablegroup preamble + CREATE UNIQUE INDEX WITH (colocation_id=...).
    {
      const auto section = ASSERT_RESULT(section_before(
          "Name: parent_p1 parent_p1_b_key", "ADD CONSTRAINT parent_p1_b_key UNIQUE"));
      ASSERT_STR_CONTAINS(
          section, Format("binary_upgrade_set_next_tablegroup_oid('$0'", leaf_tg_oid));
      ASSERT_STR_CONTAINS(section, "binary_upgrade_set_next_tablegroup_default(true)");
      ASSERT_STR_CONTAINS(section, Format("WITH (colocation_id=$0)", leaf_colo_id));
    }

    // Parent UNIQUE child: both set_next_*, no CREATE UNIQUE INDEX.
    {
      const auto section = ASSERT_RESULT(section_before(
          Format("Name: parent_p1 $0", parent_child_idx),
          Format("ADD CONSTRAINT $0 UNIQUE", parent_child_idx)));
      ASSERT_STR_CONTAINS(
          section, Format("binary_upgrade_set_next_tablegroup_oid('$0'", child_tg_oid));
      ASSERT_STR_CONTAINS(section, "binary_upgrade_set_next_tablegroup_default(true)");
      ASSERT_STR_CONTAINS(
          section, Format("yb_binary_upgrade_set_next_colocation_id('$0'", child_colo_id));
      ASSERT_EQ(section.find("CREATE UNIQUE INDEX"), std::string::npos) << section;
    }
  }

  // Restore each dump shape under yb_binary_restore.
  // No ONLY: ALTER TABLE ONLY ... DROP CONSTRAINT stays AT_DropConstraint and trips
  // Assert in YBCPrepareAlterTableCmd; without ONLY it becomes AT_DropConstraintRecurse.
  ASSERT_OK(conn.Execute("ALTER TABLE parent_p1 DROP CONSTRAINT parent_p1_b_key"));
  ASSERT_OK(conn.Execute("ALTER TABLE parent DROP CONSTRAINT parent_ab_key"));
  ASSERT_OK(conn.Execute("SET yb_binary_restore = true"));

  ASSERT_OK(conn.FetchFormat(
      "SELECT binary_upgrade_set_next_tablegroup_oid($0)", leaf_tg_oid));
  ASSERT_OK(conn.Fetch("SELECT binary_upgrade_set_next_tablegroup_default(true)"));
  ASSERT_OK(conn.ExecuteFormat(
      "CREATE UNIQUE INDEX $0 ON parent_p1 (b) WITH (colocation_id=$1)",
      kLeafOnlyIdx, leaf_colo_id));
  ASSERT_OK(conn.ExecuteFormat(
      "ALTER TABLE ONLY parent_p1 ADD CONSTRAINT $0 UNIQUE USING INDEX $0", kLeafOnlyIdx));

  ASSERT_OK(conn.FetchFormat(
      "SELECT binary_upgrade_set_next_tablegroup_oid($0)", child_tg_oid));
  ASSERT_OK(conn.Fetch("SELECT binary_upgrade_set_next_tablegroup_default(true)"));
  ASSERT_OK(conn.FetchFormat(
      "SELECT yb_binary_upgrade_set_next_colocation_id($0)", child_colo_id));
  ASSERT_OK(conn.ExecuteFormat(
      "ALTER TABLE ONLY parent_p1 ADD CONSTRAINT $0 UNIQUE (a, b)", parent_child_idx));
  ASSERT_OK(conn.Execute("SET yb_binary_restore = false"));

  auto expect_preserved = [&](const std::string& idx, PgOid tg_oid, PgOid colo_id) {
    ASSERT_EQ(ASSERT_RESULT(conn.FetchRow<PGOid>(Format(
                  "SELECT tablegroup_oid FROM yb_table_properties('$0'::regclass)", idx))),
              tg_oid);
    ASSERT_EQ(ASSERT_RESULT(conn.FetchRow<PGOid>(Format(
                  "SELECT colocation_id FROM yb_table_properties('$0'::regclass)", idx))),
              colo_id);
    expect_default_group(idx);
  };
  expect_preserved(kLeafOnlyIdx, leaf_tg_oid, leaf_colo_id);
  expect_preserved(parent_child_idx, child_tg_oid, child_colo_id);
}

TEST_F(ColocatedDBTest, MasterFailoverRetryAddTableToTablet) {
  const std::string db_name = "test_db";
  auto conn = ASSERT_RESULT(CreateColocatedDB(db_name));

  ASSERT_OK(cluster_->SetFlag(
      cluster_->GetLeaderMaster(), "TEST_stuck_add_tablet_to_table_task_enabled", "true"));

  Status s;
  std::thread insertion_thread([&] {
    s = conn.Execute("CREATE TABLE test_tbl1 (key INT PRIMARY KEY, value INT)");
  });

  // Wait for table to reach PREPARING state.
  auto conn2 = ASSERT_RESULT(ConnectToDB(db_name));
  ASSERT_NOK(WaitFor(
      [&]() {
        auto s = conn2.Fetch("SELECT * FROM test_tbl1");
        return s.ok();
      },
      MonoDelta::FromSeconds(10),
      "Wait for table to get created"));

  ASSERT_OK(cluster_->SetFlag(
      cluster_->GetLeaderMaster(), "TEST_stuck_add_tablet_to_table_task_enabled", "false"));

  ASSERT_OK(cluster_->StepDownMasterLeaderAndWaitForNewLeader());

  insertion_thread.join();
  ASSERT_OK(s);
  ASSERT_OK(conn.Execute("INSERT INTO test_tbl1 values (1, 1)"));
}

// Each colocated table which a new master leader loads as PREPARING becomes RUNNING once its own
// AddTableToTablet finishes, also when another table on the same tablet is PREPARING too. See issue
// #38982.
TEST_F(ColocatedDBTest, MasterFailoverPromotesEachPreparingTable) {
  const std::string db_name = "test_db";
  auto conn = ASSERT_RESULT(CreateColocatedDB(db_name));
  // The first colocated table creates the colocation tablet. Create it up front, so that both
  // tables below join the same tablet.
  ASSERT_OK(conn.Execute("CREATE TABLE t_first (key INT PRIMARY KEY)"));

  ASSERT_OK(cluster_->SetFlagOnMasters("TEST_stuck_add_tablet_to_table_task_enabled", "true"));
  std::array<std::atomic<int32_t>, 2> create_table_pids{};
  std::atomic<size_t> num_created_tables{0};
  TestThreadHolder thread_holder;
  for (size_t i = 0; i != create_table_pids.size(); ++i) {
    thread_holder.AddThreadFunctor(
        [this, &db_name, i, &pid = create_table_pids[i], &num_created_tables] {
      auto conn = ASSERT_RESULT(ConnectToDB(db_name));
      pid = ASSERT_RESULT(conn.FetchRow<int32_t>("SELECT pg_backend_pid()"));
      // The two concurrent DDLs conflict when the second one commits, after its table was created.
      // The conflict surfaces as a serialization error or as a read restart.
      for (;;) {
        auto status = conn.ExecuteFormat("CREATE TABLE t$0 (key INT PRIMARY KEY, value INT)", i);
        if (!HasTransactionError(status)) {
          ASSERT_OK(status);
          break;
        }
        LOG(INFO) << "Retrying CREATE TABLE t" << i << ": " << status;
      }
      ++num_created_tables;
    });
  }
  // CREATE TABLE waits for the table to become RUNNING. Kill it on failure, so the thread can be
  // joined.
  auto kill_create_tables = ScopeExit([&create_table_pids] {
    if (!HasFailure()) {
      return;
    }
    for (const auto& pid : create_table_pids) {
      if (pid) {
        kill(pid, SIGKILL);
      }
    }
  });

  ASSERT_OK(WaitFor([this, &db_name] {
    return TableHasState(db_name, "t0", master::SysTablesEntryPB::PREPARING) &&
           TableHasState(db_name, "t1", master::SysTablesEntryPB::PREPARING);
  }, MonoDelta::FromSeconds(30 * kTimeMultiplier), "Both tables PREPARING"));

  ASSERT_OK(cluster_->SetFlagOnMasters("TEST_stuck_add_tablet_to_table_task_enabled", "false"));
  ASSERT_OK(cluster_->StepDownMasterLeaderAndWaitForNewLeader());

  ASSERT_OK(WaitFor([&num_created_tables, &create_table_pids] {
    return num_created_tables == create_table_pids.size();
  }, MonoDelta::FromSeconds(30 * kTimeMultiplier), "Both tables created"));
  thread_holder.JoinAll();
  for (const auto* table : {"t0", "t1"}) {
    ASSERT_OK(conn.ExecuteFormat("INSERT INTO $0 VALUES (1, 1)", table));
  }
}

TEST_F(ColocatedDBTest, ListColocatedTables) {
  constexpr auto ns_name = "test_db";
  auto conn = ASSERT_RESULT(CreateColocatedDB(ns_name));
  ASSERT_OK(conn.Execute("CREATE TABLE colo_tbl (key INT PRIMARY KEY, value INT)"));
  ASSERT_OK(conn.Execute(
      "CREATE TABLE reg_tbl (key INT PRIMARY KEY, value INT) WITH (COLOCATION = FALSE)"));

  master::ListTablesRequestPB req;
  master::ListTablesResponsePB resp;
  req.mutable_namespace_()->set_name(ns_name);
  req.mutable_namespace_()->set_database_type(YQL_DATABASE_PGSQL);
  auto proxy = cluster_->GetLeaderMasterProxy<master::MasterDdlProxy>();
  rpc::RpcController controller;
  ASSERT_OK(proxy.ListTables(req, &resp, &controller));
  const master::ListTablesResponsePB_TableInfo *parent = nullptr, *colo = nullptr, *reg = nullptr;
  for (const auto& table_info : resp.tables()) {
    if (table_info.name() == "colo_tbl") {
      colo = &table_info;
    } else if (table_info.name() == "reg_tbl") {
      reg = &table_info;
    } else if (table_info.relation_type() == master::COLOCATED_PARENT_TABLE_RELATION) {
      parent = &table_info;
    }
  }
  ASSERT_TRUE(parent != nullptr);
  ASSERT_TRUE(colo != nullptr);
  ASSERT_TRUE(reg != nullptr);
  EXPECT_FALSE(reg->has_colocated_info());
  EXPECT_TRUE(colo->colocated_info().colocated());
  EXPECT_EQ(colo->colocated_info().parent_table_id(), parent->id());
  EXPECT_TRUE(parent->colocated_info().colocated());
  EXPECT_FALSE(parent->colocated_info().has_parent_table_id());
}

class ColocationConcurrencyTest : public ColocatedDBTest {
 protected:
  const int num_iterations = 15;
  const std::string database_name = "yugabyte";
  const std::string colocated_db_name = "colocated_db";

  void CreateTables(yb::pgwrapper::PGConn* conn, const int num_tables);

  void InsertDataIntoTable(yb::pgwrapper::PGConn* conn, std::string table_name, int num_rows = 50);

  void FKTestHelper(bool use_txn_block);

  // Disable auto analyze to prevent query plan from changing.
  void UpdateMiniClusterOptions(ExternalMiniClusterOptions* options) override {
    ColocatedDBTest::UpdateMiniClusterOptions(options);
    options->extra_tserver_flags.emplace_back(
        "--ysql_enable_auto_analyze=false");
    // TODO(#32565): remove this override once backfill pins history at its read time.  The
    // pgwrapper harness runs with timestamp_history_retention_interval_sec=0 to surface
    // stale-read-point bugs.  Here that canary trips on a known, deferred limitation instead:
    // CREATE INDEX CONCURRENTLY backfills at a fixed read time, and the DML these tests run
    // concurrently on a sibling colocated table compacts the shared parent tablet, advancing its
    // history cutoff past that read time and failing the backfill with "Snapshot too old".  Raise
    // retention beyond the test's lifetime so the cutoff can never reach a read time chosen
    // during the test.
    options->extra_tserver_flags.emplace_back(
        "--timestamp_history_retention_interval_sec=3600");
  }
};

void ColocationConcurrencyTest::CreateTables(yb::pgwrapper::PGConn* conn, const int num_tables) {
  for (int i = 1; i <= num_tables; ++i) {
    ASSERT_OK(conn->ExecuteFormat("CREATE TABLE t$0 (i int, j int)", i));
  }
}

void ColocationConcurrencyTest::InsertDataIntoTable(
    yb::pgwrapper::PGConn* conn, std::string table_name, int num_rows) {
  for (int i = 0; i < num_rows; ++i) {
    // Retry since concurrent DML operations sometimes run into Resource unavailable error.
    Status s = conn->ExecuteFormat("INSERT INTO $0 values ($1, $2)", table_name, i, i + 1);
    while (!s.ok()) {
      s = conn->ExecuteFormat("INSERT INTO $0 values ($1, $2)", table_name, i, i + 1);
    }
  }

  auto curr_rows = ASSERT_RESULT(conn->FetchRow<PGUint64>(
      Format("SELECT COUNT(*) FROM $0", table_name)));
  ASSERT_EQ(curr_rows, num_rows);
}

// Concurrent DML on table 1 + truncate table 2, where table 1 & 2 are colocated.
TEST_F(ColocationConcurrencyTest, InsertAndTruncateOnSeparateTables) {
  PGConn conn1 = ASSERT_RESULT(CreateColocatedDB(colocated_db_name));
  PGConn conn2 = ASSERT_RESULT(ConnectToDB(colocated_db_name));
  CreateTables(&conn1, 2);

  for (int i = 0; i < num_iterations; ++i) {
    // Insert 50 rows in t1.
    InsertDataIntoTable(&conn1, "t1" /* table_name */);

    std::atomic<bool> done = false;
    int counter = 0;

    // Insert rows in t2 on a separate thread.
    std::thread insertion_thread([&conn2, &done, &counter] {
      while (!done) {
        ASSERT_OK(conn2.ExecuteFormat("INSERT INTO t2 VALUES ($0, $1)", counter, ++counter));
      }
    });

    // Truncate table t1 on main thread.
    ASSERT_OK(conn1.Execute("TRUNCATE TABLE t1"));
    done = true;
    insertion_thread.join();

    // Verify t1 is empty after truncate.
    auto curr_rows = ASSERT_RESULT(conn1.FetchRow<int64_t>("SELECT COUNT(*) FROM t1"));
    ASSERT_EQ(curr_rows, 0);

    // Verify t2 has rows equal to the counter.
    curr_rows = ASSERT_RESULT(conn1.FetchRow<int64_t>("SELECT COUNT(*) FROM t2"));
    ASSERT_EQ(curr_rows, counter);

    // Reset the tables for next iteration.
    ASSERT_OK(conn1.Execute("TRUNCATE TABLE t2"));
  }
}

// Concurrent DML on table A + truncate table B using generate_series, where table A & B are
// colocated.
TEST_F(
    ColocationConcurrencyTest,
    InsertUsingGenerateSeriesAndTruncateOnSeparateTables) {
  PGConn conn1 = ASSERT_RESULT(CreateColocatedDB(colocated_db_name));
  PGConn conn2 = ASSERT_RESULT(ConnectToDB(colocated_db_name));
  CreateTables(&conn1, 2);

  for (int i = 0; i < num_iterations; ++i) {
    // Insert 50 rows in t1.
    InsertDataIntoTable(&conn1, "t1" /* table_name */);

    std::atomic<bool> done = false;
    int counter = 0;

    // Insert rows in t2 using generate_series on a separate thread.
    std::thread insertion_thread([&conn2, &done, &counter] {
      while (!done) {
        ASSERT_OK(conn2.ExecuteFormat(
            "INSERT INTO t2 values (generate_series($0,$1), generate_series($0,$1))",
            counter,
            ++counter));
      }
    });

    // Truncate t1 on main thread.
    ASSERT_OK(conn1.Execute("TRUNCATE TABLE t1"));
    done = true;
    insertion_thread.join();

    // Verify t1 is empty after truncate.
    auto curr_rows = ASSERT_RESULT(conn1.FetchRow<int64_t>("SELECT COUNT(*) FROM t1"));
    ASSERT_EQ(curr_rows, 0);

    // Verify t2 has rows equal to counter.
    curr_rows = ASSERT_RESULT(conn1.FetchRow<int64_t>("SELECT COUNT(*) FROM t2"));
    ASSERT_EQ(curr_rows, counter);

    // Reset the tables for next iteration.
    ASSERT_OK(conn1.Execute("TRUNCATE TABLE t2"));
  }
}

// Concurrent DML on table 1 + index backfill on table 2, where table 1 & 2 are colocated.
TEST_F(ColocationConcurrencyTest, InsertAndIndexBackfillOnSeparateTables) {
  PGConn conn1 = ASSERT_RESULT(CreateColocatedDB(colocated_db_name));
  PGConn conn2 = ASSERT_RESULT(ConnectToDB(colocated_db_name));
  CreateTables(&conn1, 2);

  for (int i = 0; i < num_iterations; ++i) {
    // Insert 50 rows in t1.
    InsertDataIntoTable(&conn1, "t1" /* table_name */);

    std::atomic<bool> done = false;
    int counter = 0;

    // Insert rows in t2 on a separate thread.
    std::thread insertion_thread([&conn2, &done, &counter] {
      while (!done) {
        Status s = conn2.ExecuteFormat("INSERT INTO t2 VALUES ($0, $1)", counter, counter);
        // Retry if DML operations fails.
        while (!s.ok()) {
          s = conn2.ExecuteFormat("INSERT INTO t2 VALUES ($0, $1)", counter, counter);
        }
        ++counter;
      }
    });

    // create index on t1 on a main thread.
    ASSERT_OK(conn1.Execute("CREATE INDEX CONCURRENTLY t1_idx ON t1(i ASC)"));
    done = true;
    insertion_thread.join();

    // Verify contents of t1_idx.
    const auto query = Format("SELECT * FROM t1 ORDER BY i");
    ASSERT_TRUE(ASSERT_RESULT(conn1.HasIndexScan(query)));
    const auto rows = ASSERT_RESULT((conn1.FetchRows<int32_t, int32_t>(query)));
    ASSERT_EQ(rows.size(), 50);
    auto index = 0;
    for (const auto& [i_val, _] : rows) {
      ASSERT_EQ(i_val, index++);
    }

    // Verify t2 has rows equal to counter.
    auto curr_rows = ASSERT_RESULT(conn1.FetchRow<int64_t>("SELECT COUNT(*) FROM t2"));
    ASSERT_EQ(curr_rows, counter);

    // Reset the tables for next iteration.
    ASSERT_OK(conn1.ExecuteFormat("DROP INDEX t1_idx"));
    ASSERT_OK(conn1.ExecuteFormat("TRUNCATE TABLE t1"));
    ASSERT_OK(conn1.ExecuteFormat("TRUNCATE TABLE t2"));
  }
}

// Remove GTEST_SKIP() after #15081 is resolved.
// Concurrent DML(Insert,Update, delete) + index backfill on same table, where table is colocated.
TEST_F(ColocationConcurrencyTest, UpdateAndIndexBackfillOnSameTable) {
  GTEST_SKIP();
  PGConn conn1 = ASSERT_RESULT(CreateColocatedDB(colocated_db_name));
  PGConn conn2 = ASSERT_RESULT(ConnectToDB(colocated_db_name));
  CreateTables(&conn1, 1);

  for (int i = 0; i < num_iterations; ++i) {
    // Insert 50 rows in t1.
    InsertDataIntoTable(&conn1, "t1" /* table_name */);

    std::atomic<bool> done = false;
    int counter = 0;

    std::thread dml_thread([&conn2, &done, &counter] {
      // Insert, Update and delete rows in t1. This sometimes throw a Network error stating resource
      // unavailable. To overcome this, we retry the DML operation.
      while (!done) {
        Status s =
            conn2.ExecuteFormat("INSERT INTO t1 VALUES ($0, $1)", counter + 50, counter + 50);
        while (!s.ok()) {
          s = conn2.ExecuteFormat("INSERT INTO t1 VALUES ($0, $1)", counter + 50, counter + 50);
        }
        s = conn2.ExecuteFormat("UPDATE t1 SET j = j + $0 WHERE i > 0", counter);
        while (!s.ok()) {
          s = conn2.ExecuteFormat("UPDATE t1 SET j = j + $0 WHERE i > 0", counter);
        }
        s = conn2.ExecuteFormat("DELETE FROM t1 where i=$0", counter);
        while (!s.ok()) {
          s = conn2.ExecuteFormat("DELETE FROM t1 where i=$0", counter);
        }

        counter++;
      }
    });

    // create index on t1 in a separate thread.
    Status s = conn1.Execute("CREATE INDEX CONCURRENTLY t1_idx ON t1(i ASC)");
    while (!s.ok()) {
      s = conn1.Execute("CREATE INDEX CONCURRENTLY t1_idx ON t1(i ASC)");
    }
    done = true;
    dml_thread.join();

    // Verify contents of t1_idx.
    std::string query = "SELECT * FROM t1 ORDER BY i";
    ASSERT_TRUE(ASSERT_RESULT(conn1.HasIndexScan(query)));
    ASSERT_OK(conn1.FetchMatrix(query, 50, 2));

    // Reset the table for next iteration.
    ASSERT_OK(conn1.ExecuteFormat("DROP INDEX t1_idx"));
    ASSERT_OK(conn1.ExecuteFormat("TRUNCATE TABLE t1"));
  }
}

// Concurrent DMLs (delete, update) on different colocated tables, with unique constraints.
TEST_F(ColocationConcurrencyTest, UpdateAndDeleteOnSeparateTables) {
  PGConn conn1 = ASSERT_RESULT(CreateColocatedDB(colocated_db_name));
  PGConn conn2 = ASSERT_RESULT(ConnectToDB(colocated_db_name));
  ASSERT_OK(conn1.ExecuteFormat("CREATE TABLE t1 (a int, b int, UNIQUE(a,b))"));
  ASSERT_OK(conn1.ExecuteFormat("CREATE TABLE t2 (i int UNIQUE, j int)"));

  for (int i = 0; i < num_iterations; ++i) {
    // Insert 50 rows in t1.
    InsertDataIntoTable(&conn1, "t1" /* table_name */);

    InsertDataIntoTable(&conn1, "t2" /* table_name */);

    std::atomic<bool> done = false;
    int counter = 0;

    // Update operation on t1 in a separate thread.
    std::thread update_values_thread([&conn1, &done, &counter] {
      while (!done) {
        Status s = conn1.ExecuteFormat("UPDATE t1 SET a = a * $0 WHERE b%2 = 0", counter);
        while (!s.ok()) {
          s = conn1.ExecuteFormat("UPDATE t1 SET a = a * $0 WHERE b%2 = 0", counter);
        }
        ++counter;
      }
    });

    // Delete 25 rows in t2
    ASSERT_OK(conn2.Execute("DELETE FROM t2 where i%2 = 0"));
    done = true;
    update_values_thread.join();

    // Verify t1 has 50 rows.
    auto curr_rows = ASSERT_RESULT(conn1.FetchRow<int64_t>("SELECT COUNT(*) FROM t1"));
    ASSERT_EQ(curr_rows, 50);

    // Verify t2 has 25 rows
    curr_rows = ASSERT_RESULT(conn1.FetchRow<int64_t>("SELECT COUNT(*) FROM t2"));
    ASSERT_EQ(curr_rows, 25);

    // Reset the tables for next iteration.
    ASSERT_OK(conn1.ExecuteFormat("TRUNCATE TABLE t1"));
    ASSERT_OK(conn1.ExecuteFormat("TRUNCATE TABLE t2"));
  }
}

// TODO: Remove GTEST_SKIP() after 14468 is resolved.
// Concurrent DDL (create/alter/drop) + DML operation on same colocated table.
TEST_F(ColocationConcurrencyTest, AlterAndUpdateOnSameTable) {
  GTEST_SKIP();
  PGConn conn1 = ASSERT_RESULT(ConnectToDB(database_name));
  ASSERT_OK(conn1.ExecuteFormat("CREATE DATABASE $0 WITH COLOCATION = true", colocated_db_name));
  conn1 = ASSERT_RESULT(ConnectToDB(colocated_db_name));
  PGConn conn2 = ASSERT_RESULT(ConnectToDB(colocated_db_name));

  for (int i = 0; i < num_iterations; ++i) {
    // Insert 50 rows in t1.
    ASSERT_OK(conn1.ExecuteFormat("CREATE TABLE t1 (i int, j int)"));
    InsertDataIntoTable(&conn1, "t1" /* table_name */);

    std::atomic<bool> done = false;
    int counter = 0;

    // Update rows in t1 on a separate thread.
    std::thread update_thread([&conn2, &done, &counter] {
      while (!done) {
        Status s = conn2.ExecuteFormat("UPDATE t1 SET j = j * $0 WHERE i > 0", counter);
        while (!s.ok()) {
          s = conn2.ExecuteFormat("UPDATE t1 SET j = j * $0 WHERE i > 0", counter);
        }
        ++counter;
      }
    });

    // Add a column in t1 on the main thread.
    Status s = conn1.Execute("ALTER TABLE t1 ADD COLUMN k INT DEFAULT 0");
    while (!s.ok()) {
      s = conn1.Execute("ALTER TABLE t1 ADD COLUMN k INT DEFAULT 0");
    }
    done = true;
    update_thread.join();

    // Verify that t1 has 3 columns.
    const auto query =
        "SELECT column_name, data_type FROM information_schema.columns WHERE table_name = 't1'";
    ASSERT_OK(conn1.FetchMatrix(query, 3, 2));

    // Verify t1 has 50 rows.
    auto curr_rows = ASSERT_RESULT(conn1.FetchRow<int64_t>("SELECT COUNT(*) FROM t1"));
    ASSERT_EQ(curr_rows, 50);

    // Reset the table for next iteration.
    ASSERT_OK(conn1.ExecuteFormat("DROP TABLE t1"));
  }
}

// Concurrent transactions on different colocated tables.
TEST_F(ColocationConcurrencyTest, TxnsOnSeparateTables) {
  PGConn conn1 = ASSERT_RESULT(ConnectToDB(database_name));
  ASSERT_OK(conn1.ExecuteFormat("CREATE DATABASE $0 WITH COLOCATION = true", colocated_db_name));
  conn1 = ASSERT_RESULT(ConnectToDB(colocated_db_name));
  PGConn conn2 = ASSERT_RESULT(ConnectToDB(colocated_db_name));
  CreateTables(&conn1, 2);

  for (int i = 0; i < num_iterations; ++i) {
    std::atomic<bool> done = false;
    int counter = 0;

    // Insert 50 rows in t1 on a separate thread.
    std::thread insert_thread([&conn2, &done, &counter] {
      // The previous iteration's TRUNCATE TABLE t2 is a table rewrite that drops the old DocDB
      // relfilenode and creates a new one. conn2 may still have the old relfilenode cached, so its
      // first INSERT can fail with OBJECT_NOT_FOUND until conn2's catalog refreshes via heartbeat.
      // Restart the transaction until the inserts land, resetting counter each attempt since
      // ROLLBACK discards the inserts of the aborted transaction.
      while (!done) {
        ASSERT_OK(conn2.Execute("BEGIN"));
        counter = 0;
        Status s;
        while (!done) {
          s = conn2.ExecuteFormat("INSERT INTO t2 values ($0)", counter + 1);
          if (!s.ok()) {
            break;
          }
          ++counter;
        }
        if (s.ok()) {
          ASSERT_OK(conn2.Execute("COMMIT"));
          return;
        }
        ASSERT_OK(conn2.Execute("ROLLBACK"));
      }
    });

    ASSERT_OK(conn1.Execute("BEGIN"));
    for (int j = 0; j < 50; j++) {
      ASSERT_OK(conn1.ExecuteFormat("INSERT INTO t1 values ($0)", j));
    }
    ASSERT_OK(conn1.Execute("COMMIT"));
    done = true;
    insert_thread.join();

    // Verify t1 has 50 rows.
    auto curr_rows = ASSERT_RESULT(conn1.FetchRow<int64_t>("SELECT COUNT(*) FROM t1"));
    ASSERT_EQ(curr_rows, 50);

    // Verify t2 has rows equal to counter.
    curr_rows = ASSERT_RESULT(conn1.FetchRow<int64_t>("SELECT COUNT(*) FROM t2"));
    ASSERT_EQ(curr_rows, counter);

    // Reset the tables for next iteration.
    ASSERT_OK(conn1.ExecuteFormat("TRUNCATE TABLE t1"));
    ASSERT_OK(conn1.ExecuteFormat("TRUNCATE TABLE t2"));

    // Heart beat delay for catalog refresh due to TRUNCATE.
    SleepFor(MonoDelta::FromSeconds(1));
  }
}

void ColocationConcurrencyTest::FKTestHelper(bool use_txn_block) {
  PGConn conn1 = ASSERT_RESULT(ConnectToDB(database_name));
  ASSERT_OK(conn1.ExecuteFormat("CREATE DATABASE $0 WITH COLOCATION = true", colocated_db_name));
  conn1 = ASSERT_RESULT(ConnectToDB(colocated_db_name));
  ASSERT_OK(conn1.ExecuteFormat("CREATE TABLE t1 (a int PRIMARY KEY, b int)"));
  ASSERT_OK(
      conn1.ExecuteFormat("CREATE TABLE t2 (i int, j int REFERENCES t1(a) ON DELETE CASCADE)"));
  PGConn conn2 = ASSERT_RESULT(ConnectToDB(colocated_db_name));
  const int thread_iterations = 5;
  const int thread_insertions = 10;

  for (int i = 0; i < num_iterations; ++i) {
    std::vector<std::thread> threads;
    std::atomic<int> counter(1);

    LOG(INFO) << "Test iteration number " << i + 1;
    for (int conn_number = 1; conn_number <= 2; ++conn_number) {
      PGConn* conn = conn_number == 1 ? &conn1 : &conn2;
      threads.emplace_back([conn, use_txn_block, &counter]() {
      for (int j = 0; j < thread_iterations; ++j) {
        if (use_txn_block) {
          ASSERT_OK(conn->ExecuteFormat("BEGIN"));
        }
        for (int k = 0; k < thread_insertions; ++k) {
          int id_value = counter++;
          ASSERT_OK(conn->ExecuteFormat("INSERT INTO t1 values ($0, $1)", id_value, id_value));
          ASSERT_OK(conn->ExecuteFormat("INSERT INTO t2 values ($0, $1)", id_value, id_value));
        }
        if (use_txn_block) {
          ASSERT_OK(conn->ExecuteFormat("COMMIT"));
        }
        // Verify insert prevention due to FK constraints.
        auto s = conn->Execute("INSERT INTO t2 VALUES (999, 999)");
        ASSERT_FALSE(s.ok());
        ASSERT_EQ(PgsqlError(s), YBPgErrorCode::YB_PG_FOREIGN_KEY_VIOLATION);
        ASSERT_STR_CONTAINS(s.ToString(), "violates foreign key constraint");
      }
      });
    }

    for (auto& thread : threads) {
      thread.join();
    }

    const int final_count = thread_insertions * thread_iterations * 2;
    // Verify for CASCADE behaviour.
    ASSERT_OK(conn1.ExecuteFormat("DELETE FROM t1 where a = $0", final_count));

    auto curr_rows = ASSERT_RESULT(conn1.FetchRow<int64_t>(
        Format("SELECT COUNT(*) FROM t2 where j = $0", final_count)));
    ASSERT_EQ(curr_rows, 0);

    curr_rows = ASSERT_RESULT(conn1.FetchRow<int64_t>(
        Format("SELECT COUNT(*) FROM t1 where a = $0", final_count)));
    ASSERT_EQ(curr_rows, 0);

    curr_rows = ASSERT_RESULT(conn1.FetchRow<int64_t>("SELECT COUNT(*) FROM t1"));
    ASSERT_EQ(curr_rows, final_count - 1);

    curr_rows = ASSERT_RESULT(conn1.FetchRow<int64_t>("SELECT COUNT(*) FROM t2"));
    ASSERT_EQ(curr_rows, final_count - 1);

    // Reset the tables for next iteration.
    ASSERT_OK(conn1.Execute("TRUNCATE TABLE t1 CASCADE"));
    curr_rows = ASSERT_RESULT(conn1.FetchRow<int64_t>("SELECT COUNT(*) FROM t1"));
    ASSERT_EQ(curr_rows, 0);
    curr_rows = ASSERT_RESULT(conn1.FetchRow<int64_t>("SELECT COUNT(*) FROM t2"));
    ASSERT_EQ(curr_rows, 0);

    // Heart beat delay for catalog refresh due to TRUNCATE.
    SleepFor(MonoDelta::FromSeconds(1));
  }
}


// Concurrent DMLs on two tables with Foreign key relationship.
TEST_F(ColocationConcurrencyTest, InsertOnTablesWithFK) {
  FKTestHelper(false /* use_txn_block */);
}

// Transaction on two tables with FK relationship.
TEST_F(ColocationConcurrencyTest, TransactionsOnTablesWithFK) {
  FKTestHelper(true /* use_txn_block */);
}

}  // namespace pgwrapper
}  // namespace yb
