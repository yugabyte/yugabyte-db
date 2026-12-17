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
#include <string>
#include <vector>

#include "yb/common/entity_ids_types.h"

#include "yb/util/status_fwd.h"

namespace yb {

static const uint32_t kPgSequencesDataTableOid = 0xFFFF;
static const uint32_t kPgSequencesDataDatabaseOid = 0xFFFF;

static const uint32_t kPgIndexTableOid = 2610;  // Hardcoded for pg_index. (in pg_index.h)
static const uint32_t kPgNamespaceTableOid = 2615; // Hardcoded for pg_namespace.
                                                   // (in pg_namespace.h)
static const uint32_t kPgClassTableOid = 1259;  // Hardcoded for pg_class. (in pg_class.h)
static const uint32_t kPgDatabaseTableOid = 1262;  // Hardcoded for pg_database. (in pg_database.h)
static const uint32_t kPgFirstNormalObjectId = 16384; // Hardcoded in transam.h
// We include some OIDs that would be signed with int32_t to allow checking the Postgres logic that
// handles those.  See PgLibPqLargeOidTest.LargeOid test.
static const uint32_t kPgUpperBoundNormalObjectId = 2'199'999'999; // upper bound is exclusive
// Secondary OID space is used by xCluster when a database is a target.  Starting point has been
// chosen so it starts at a nice human readable number, 2'200'000'000 = 0x83'21'56'00.
static const uint32_t kPgFirstSecondarySpaceObjectId = kPgUpperBoundNormalObjectId + 1;
static const uint32_t kPgUpperBoundSecondarySpaceObjectId = 0xff'ff'ff'ff; // exclusive
static const uint32_t kPgYbTablegroupTableOid = 8036;  // Hardcoded in pg_yb_tablegroup.h
static const uint32_t kPgSequencesTableOid = 2224;  // Hardcoded for pg_sequence. (in pg_sequence.h)
static const uint32_t kPgYbMigrationTableOid = 8027;  // Hardcoded for pg_yb_migration.
                                                      // (in pg_yb_migration.h)
static const uint32_t kPgAttributeTableOid = 1249;    // Hardcoded for pg_attribute.
                                                      // (in pg_attribute.h)
static const uint32_t kPgEnumTableOid = 3501;         // Hardcoded for pg_enum (in pg_enum.h).
static const uint32_t kPgTypeTableOid = 1247;         // Hardcoded for pg_type (in pg_type.h)
static const uint32_t kTemplate1Oid = 1;              // Hardcoded for template1. (in initdb.c)
static const uint32_t kPgPostgresDbOid = 5;           // Hardcoded for postgres. (in pg_database.h)

// Returns true for database OIDs that are system-internal and should not get
// per-DB cgroup/pool treatment under QoS.  Currently: system_postgres (the
// synthetic namespace that holds sequences_data, OID 0xFFFF) and template1.
inline bool IsQosSystemDatabaseOid(uint32_t db_oid) {
  return db_oid == kPgSequencesDataDatabaseOid || db_oid == kTemplate1Oid;
}

// Hardcoded for pg_yb_invalidation_messages hardcoded (in pg_yb_invalidation_messages.h).
static const uint32_t kPgYbInvalidationMessagesTableOid = 8080;

// Hardcoded for pg_yb_catalog_version (in pg_yb_catalog_version.h).
static const uint32_t kPgYbCatalogVersionTableOid = 8010;

// Hardcoded for pg_publication (in pg_publication.h).
static const uint32_t kPgPublicationOid = 6104;

// Hardcoded for pg_publication_rel (in pg_publication_rel.h).
static const uint32_t kPgPublicationRelOid = 6106;

// Hardcoded for pg_publication_rel_prpubid_index (in pg_publication_rel.h).
static const uint32_t kPgPublicationRelPrpubidIndexOid = 6116;

// Hardcoded for pg_inherits (in pg_inherits.h).
static const uint32_t kPgInheritsTableOid = 2611;

// Hardcoded for pg_replication_origin (in pg_replication_origin.h).
static const uint32_t kPgReplicationOriginOid = 6000;

// Catalog tables that logical replication also polls when
// ysql_yb_enable_replication_slot_transactional_ddl is on.
inline constexpr std::array<uint32_t, 3> kTxnDdlCatalogTableOids = {
    kPgAttributeTableOid, kPgNamespaceTableOid, kPgPublicationRelPrpubidIndexOid};

// Catalog tables that logical replication also polls for the CDC table
// (TEST_cdcsdk_enable_cdc_table). Without transactional DDL, the reader of the CDC table moves its
// catalog at their changes, for the column names, types and enum labels that it decodes with.
// pg_attribute is also in kTxnDdlCatalogTableOids.
inline constexpr std::array<uint32_t, 3> kCdcTableCatalogTableOids = {
    kPgAttributeTableOid, kPgTypeTableOid, kPgEnumTableOid};

// Catalog tables whose changes can change the tables of a publication: a table created or
// rewritten, a publication changed. For the CDC table, the master reads the tables in scope again
// at a change to one of them, and the walsender's reader moves its catalog to the change.
// pg_inherits is not among them: a partition that is created, attached or detached has its row
// in pg_class changed by the same transaction.
inline constexpr std::array<uint32_t, 3> kPublicationCatalogTableOids = {
    kPgPublicationOid, kPgPublicationRelOid, kPgClassTableOid};

extern const TableId kPgProcTableId;
extern const TableId kPgYbCatalogVersionTableId;
extern const TableId kPgYbCatalogVersionTableIdPriorVersion;
extern const TableId kPgTablespaceTableId;
extern const TableId kPgSequencesDataTableId;
extern const std::string kPgSequencesDataNamespaceId;

// Get YB namespace id for a Postgres database.
NamespaceId GetPgsqlNamespaceId(uint32_t database_oid);

// Get YB table id for a Postgres table.
TableId GetPgsqlTableId(uint32_t database_oid, uint32_t table_oid);

// Appends the kCdcTableCatalogTableOids tables of the database that table_ids does not have yet.
void AppendCdcTableCatalogTableIds(uint32_t database_oid, std::vector<TableId>* table_ids);

// Get YB tablegroup id for a Postgres tablegroup.
TablegroupId GetPgsqlTablegroupId(uint32_t database_oid, uint32_t tablegroup_oid);

// Get YB tablespace id for a Postgres tablespace.
TablespaceId GetPgsqlTablespaceId(uint32_t tablespace_oid);

// Is the namespace/table id a Postgres database or table id?
bool IsPgsqlId(std::string_view id);

// Get Postgres database and table oids from a YB namespace/table id.
Result<uint32_t> GetPgsqlDatabaseOid(NamespaceIdView namespace_id);
Result<uint32_t> GetPgsqlTableOid(TableIdView table_id);
Result<uint32_t> GetPgsqlTablegroupOid(const TablegroupId& tablegroup_id);
Result<uint32_t> GetPgsqlTablegroupOidByTableId(const TableId& table_id);
Result<uint32_t> GetPgsqlDatabaseOidByTableId(const TableId& table_id);
Result<uint32_t> GetPgsqlDatabaseOidByTablegroupId(const TablegroupId& tablegroup_id);
Result<uint32_t> GetPgsqlTablespaceOid(const TablespaceId& tablespace_id);

// Construct the tablegroup id for the restore side corresponding to the backup tablegroup id.
Result<TableId> GetRestoreTargetTablegroupId(
    const NamespaceId& restore_target_namespace_id, const TableId& backup_source_tablegroup_id);
// Construct the table id at the restore target side that corresponds to the old table
// coming from backup side.
Result<TableId> GetRestoreTargetTableIdUsingRelfilenode(
    const NamespaceId& restore_target_namespace_id, const TableId& backup_source_table_id);

// NOTE: Only catalog table oids are allowed.
TableId GetPriorVersionYsqlCatalogTableId(uint32_t database_oid, uint32_t table_oid);

// If this is a YSQL catalog table, then is it the previous version?
// Returns false for user tables.
bool IsPriorVersionYsqlCatalogTable(const TableId& table_id);

// If this is a YSQL catalog table, then is it the current version?
// Returns false for user tables.
bool IsCurrentVersionYsqlCatalogTable(TableIdView table_id);

}  // namespace yb
