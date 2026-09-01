// Licensed to the Apache Software Foundation (ASF) under one
// or more contributor license agreements.  See the NOTICE file
// distributed with this work for additional information
// regarding copyright ownership.  The ASF licenses this file
// to you under the Apache License, Version 2.0 (the
// "License"); you may not use this file except in compliance
// with the License.  You may obtain a copy of the License at
//
//   http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing,
// software distributed under the License is distributed on an
// "AS IS" BASIS, WITHOUT WARRANTIES OR CONDITIONS OF ANY
// KIND, either express or implied.  See the License for the
// specific language governing permissions and limitations
// under the License.
//
// The following only applies to changes made to this file as part of YugabyteDB development.
//
// Portions Copyright (c) YugabyteDB, Inc.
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

#include "yb/tablet/tablet_metadata.h"

#include <algorithm>
#include <mutex>
#include <string>
#include <unordered_set>

#include "yb/ash/wait_state.h"

#include "yb/common/colocated_util.h"
#include "yb/common/entity_ids.h"
#include "yb/common/schema.h"
#include "yb/common/wire_protocol.h"

#include "yb/consensus/consensus_util.h"

#include "yb/docdb/doc_read_context.h"
#include "yb/docdb/docdb_rocksdb_util.h"
#include "yb/docdb/docdb_util.h"
#include "yb/docdb/key_bounds.h"

#include "yb/dockv/reader_projection.h"

#include "yb/gutil/map-util.h"
#include "yb/gutil/stl_util.h"

#include "yb/master/sys_catalog_constants.h"

#include "yb/qlexpr/index.h"

#include "yb/rocksdb/db.h"
#include "yb/rocksdb/options.h"

#include "yb/tablet/metadata.pb.h"
#include "yb/tablet/tablet_options.h"

#include "yb/util/debug-util.h"
#include "yb/util/debug/trace_event.h"
#include "yb/util/flags.h"
#include "yb/util/format.h"
#include "yb/util/logging.h"
#include "yb/util/pb_util.h"
#include "yb/util/result.h"
#include "yb/util/status.h"
#include "yb/util/status_format.h"
#include "yb/util/status_log.h"
#include "yb/util/std_util.h"
#include "yb/util/storage_tier.h"
#include "yb/util/sync_point.h"
#include "yb/util/trace.h"

DEPRECATE_FLAG(bool, enable_tablet_orphaned_block_deletion, "10_2022");

DECLARE_bool(enable_tiered_storage);

DEFINE_test_flag(bool, invalidate_last_change_metadata_op, false,
    "Used in tests to update last_flushed_change_metadata_op_id to -1.-1 to simulate "
    "behavior of old code");

DEFINE_test_flag(bool, skip_metadata_backfill_done, false,
    "Used in tests to skip triggering of RaftGroupMetadata::OnBackfillDone().");

DEFINE_test_flag(bool, skip_metadata_non_concurrent_index_done, false,
    "Used in tests to skip triggering of RaftGroupMetadata::OnNonConcurrentIndexDone().");

// Forces RaftGroupMetadata::IsLazySuperblockFlushEnabled() to return true for ALL tablets in
// this process, bypassing the usual gating on colocated() / IsSysCatalog() / etc.
//
// This exists only because TabletTestHarness (and YBTabletTest on top of it) currently hardcodes
// colocated=false when constructing the tablet's RaftGroupMetadata, and there is no test hook to
// flip RaftGroupMetadata::colocated_ post-construction. As a result, unit tests that need to
// exercise code paths gated on IsLazySuperblockFlushEnabled() (e.g. the RBS log-shipping clamp
// in RemoteBootstrapSession::InitBootstrapSession that keeps at least
// kMinSegmentsToReplayWithLazySuperblockFlush trailing WAL segments) cannot reach those branches
// without this flag.
//
// TODO: replace with a proper test fixture once TabletTestHarness gains a way to create colocated
// tablet metadata (e.g. an Options::colocated knob plumbed through CreateTestTablet). Until then
// callers should set this only in narrow unit tests and reset it immediately after.
DEFINE_test_flag(bool, force_lazy_superblock_flush, false,
    "If true, RaftGroupMetadata::IsLazySuperblockFlushEnabled() returns true regardless of "
    "tablet metadata. Tests-only escape hatch; do not enable in production code paths.");

// Only used for colocated table creation currently.
// The flag is non-runtime so that if it is changed from true to false, the node restarts and the
// unflushed committed CHANGE_METADATA_OP WAL entries are applied and flushed during the tablet
// bootstrap.
DEFINE_NON_RUNTIME_bool(lazily_flush_superblock, true,
    "Flushes the superblock lazily on metadata update. Only used for colocated table creation "
    "currently.");

DEFINE_RUNTIME_bool(enable_schema_version_check, yb::kIsDebug,
    "Whether to check existence of given schema version in CheckCotablePacking and "
    "CheckColocationPacking. If it's off, always return Status::OK().");

METRIC_DEFINE_entity(table);

using std::string;


namespace yb::tablet {

using dockv::Partition;
using util::DereferencedEqual;
using util::MapsEqual;
using qlexpr::IndexInfo;
using qlexpr::IndexMap;

namespace {

Result<Uuid> ParseCotableId(Primary primary, const TableId& table_id) {
  return primary ? Uuid::Nil() : Uuid::FromHexString(table_id);
}

std::string MakeTableInfoLogPrefix(
    const std::string& tablet_log_prefix, Primary primary, const TableId& table_id) {
  return primary ? tablet_log_prefix : Format("TBL $0 $1", table_id, tablet_log_prefix);
}

std::string MakeTabletDirName(const TabletId& tablet_id) {
  return Format("tablet-$0", tablet_id);
}

template <typename Filter, typename... Other>
inline bool DoApplyFilter0(const TableInfoPtr& info, Filter&& filter, Other&&...) {
  static_assert(sizeof...(Other) == 0);
  return filter(info);
}

template <typename... Filter>
inline bool DoApplyFilter(const TableInfoPtr& info, Filter&&... filter) {
  if constexpr (sizeof...(Filter) == 0) {
    return true;
  } else {
    return DoApplyFilter0(info, std::forward<Filter>(filter)...);
  }
}

// Using variadic template args to be able to pass no filter at all.
template <typename... Filter>
std::vector<TableInfoPtr> DoCollectTableInfos(const TableInfoMap& tables, Filter&&... filter) {
  std::vector<TableInfoPtr> result;
  result.reserve(tables.size());
  for (const auto& [_, info] : tables) {
    if (DoApplyFilter(info, std::forward<Filter>(filter)...)) {
      result.push_back(info);
    }
  }
  return result;
}

} // namespace

const int64 kNoDurableMemStore = -1;

// ============================================================================
//  Raft group metadata
// ============================================================================

TableInfo::TableInfo(const std::string& log_prefix_,
                     TableType table_type,
                     SkipTableTombstoneCheck skip_table_tombstone_check,
                     PrivateTag)
    : log_prefix(log_prefix_),
      doc_read_context(new docdb::DocReadContext(
          log_prefix, table_type, docdb::Index::kFalse,
          std::make_shared<dockv::SchemaPackingRegistry>(log_prefix_))),
      index_map(std::make_shared<IndexMap>()),
      skip_table_tombstone_check(skip_table_tombstone_check) {
  CompleteInit();
}

TableInfo::TableInfo(const std::string& tablet_log_prefix,
                     Primary primary,
                     std::string table_id_,
                     std::string namespace_name,
                     NamespaceId namespace_id,
                     std::string table_name,
                     TableType table_type,
                     const Schema& schema,
                     const IndexMap& index_map,
                     const std::optional<IndexInfo>& index_info,
                     const SchemaVersion schema_version,
                     dockv::PartitionSchema partition_schema,
                     const OpId& op_id_,
                     HybridTime ht,
                     TableId pg_table_id_,
                     SkipTableTombstoneCheck skip_table_tombstone_check_)
    : table_id(std::move(table_id_)),
      namespace_name(std::move(namespace_name)),
      namespace_id(std::move(namespace_id)),
      table_name(std::move(table_name)),
      table_type(table_type),
      cotable_id(CHECK_RESULT(ParseCotableId(primary, table_id))),
      log_prefix(MakeTableInfoLogPrefix(tablet_log_prefix, primary, table_id)),
      doc_read_context(std::make_shared<docdb::DocReadContext>(
          log_prefix, table_type, docdb::Index(index_info.has_value()),
          std::make_shared<dockv::SchemaPackingRegistry>(log_prefix), schema, schema_version)),
      index_map(std::make_shared<IndexMap>(index_map)),
      index_info(index_info ? new IndexInfo(*index_info) : nullptr),
      schema_version(schema_version),
      partition_schema(std::move(partition_schema)),
      op_id(op_id_),
      hybrid_time(ht),
      pg_table_id(std::move(pg_table_id_)),
      skip_table_tombstone_check(skip_table_tombstone_check_) {
  CompleteInit();
}

TableInfo::TableInfo(const TableInfo& other,
                     const Schema& schema,
                     const IndexMap& index_map,
                     const std::vector<DeletedColumn>& deleted_cols,
                     const SchemaVersion schema_version)
    : table_id(other.table_id),
      namespace_name(other.namespace_name),
      namespace_id(other.namespace_id),
      table_name(other.table_name),
      table_type(other.table_type),
      cotable_id(other.cotable_id),
      log_prefix(other.log_prefix),
      doc_read_context(schema_version != other.schema_version
          ? std::make_shared<docdb::DocReadContext>(
              *other.doc_read_context, schema, schema_version)
          : std::make_shared<docdb::DocReadContext>(*other.doc_read_context)),
      index_map(std::make_shared<IndexMap>(index_map)),
      index_info(other.index_info ? new IndexInfo(*other.index_info) : nullptr),
      schema_version(schema_version),
      partition_schema(other.partition_schema),
      op_id(other.op_id),
      hybrid_time(other.hybrid_time),
      pg_table_id(other.pg_table_id),
      skip_table_tombstone_check(other.skip_table_tombstone_check),
      deleted_cols(other.deleted_cols),
      cdcsdk_schema_version_boundaries(other.cdcsdk_schema_version_boundaries),
      vector_index_deactivated_ht(other.vector_index_deactivated_ht),
      vector_reverse_mapping_repair_pending(other.vector_reverse_mapping_repair_pending) {
  this->deleted_cols.insert(this->deleted_cols.end(), deleted_cols.begin(), deleted_cols.end());
  CompleteInit();
}

// Specific case, use for schema update when schema version change does not required.
// Example: MarkBackfillDone, refer to https://github.com/yugabyte/yugabyte-db/issues/19544.
TableInfo::TableInfo(const TableInfo& other,
                     const Schema& schema)
    : table_id(other.table_id),
      namespace_name(other.namespace_name),
      namespace_id(other.namespace_id),
      table_name(other.table_name),
      table_type(other.table_type),
      cotable_id(other.cotable_id),
      log_prefix(other.log_prefix),
      doc_read_context(std::make_shared<docdb::DocReadContext>(*other.doc_read_context, schema)),
      index_map(std::make_shared<IndexMap>(*other.index_map)),
      index_info(other.index_info ? new IndexInfo(*other.index_info) : nullptr),
      schema_version(other.schema_version),
      partition_schema(other.partition_schema),
      op_id(other.op_id),
      hybrid_time(other.hybrid_time),
      pg_table_id(other.pg_table_id),
      skip_table_tombstone_check(other.skip_table_tombstone_check),
      deleted_cols(other.deleted_cols),
      cdcsdk_schema_version_boundaries(other.cdcsdk_schema_version_boundaries),
      vector_index_deactivated_ht(other.vector_index_deactivated_ht),
      vector_reverse_mapping_repair_pending(other.vector_reverse_mapping_repair_pending) {
  CompleteInit();
}

TableInfo::TableInfo(const TableInfo& other, SchemaVersion min_schema_version)
    : table_id(other.table_id),
      namespace_name(other.namespace_name),
      namespace_id(other.namespace_id),
      table_name(other.table_name),
      table_type(other.table_type),
      cotable_id(other.cotable_id),
      log_prefix(other.log_prefix),
      doc_read_context(std::make_shared<docdb::DocReadContext>(
          *other.doc_read_context, std::min(min_schema_version, other.schema_version))),
      index_map(std::make_shared<IndexMap>(*other.index_map)),
      index_info(other.index_info ? new IndexInfo(*other.index_info) : nullptr),
      schema_version(other.schema_version),
      partition_schema(other.partition_schema),
      op_id(other.op_id),
      hybrid_time(other.hybrid_time),
      pg_table_id(other.pg_table_id),
      skip_table_tombstone_check(other.skip_table_tombstone_check),
      deleted_cols(other.deleted_cols),
      cdcsdk_schema_version_boundaries(other.cdcsdk_schema_version_boundaries),
      vector_index_deactivated_ht(other.vector_index_deactivated_ht),
      vector_reverse_mapping_repair_pending(other.vector_reverse_mapping_repair_pending) {
  // Prune boundaries together with the packings dropped by this copy.
  const auto min_version = std::min(min_schema_version, other.schema_version);
  cdcsdk_schema_version_boundaries.erase(
      cdcsdk_schema_version_boundaries.begin(),
      cdcsdk_schema_version_boundaries.lower_bound(min_version));
  CompleteInit();
}

TableInfo::~TableInfo() = default;

void TableInfo::CompleteInit() {
  if (IsVectorIndex()) {
    doc_read_context->vector_idx_options = index_info->vector_idx_options();
    LOG_IF(DFATAL, !index_info->birth_time()) << "Vector index without birth time: " << ToString();
  }

  if (!index_info || !index_info->is_unique()) {
    return;
  }
  unique_index_key_projection = std::make_shared<dockv::ReaderProjection>(
      doc_read_context->schema(), index_info->index_key_column_ids());
}

Result<TableInfoPtr> TableInfo::LoadFromPB(
    const std::string& tablet_log_prefix, const TableId& primary_table_id, const TableInfoPB& pb) {
  Primary primary(primary_table_id == pb.table_id());
  auto log_prefix = MakeTableInfoLogPrefix(tablet_log_prefix, primary, pb.table_id());
  auto result = std::make_shared<TableInfo>(log_prefix, pb.table_type(),
      SkipTableTombstoneCheck::kFalse, PrivateTag());
  RETURN_NOT_OK(result->DoLoadFromPB(primary, pb));
  result->CompleteInit();
  // Repairs superblocks written by a restore that kept the restored columns as deleted.
  result->EraseDeletedColumnsInSchema();
  return result;
}

// A PITR to before a DROP COLUMN brings the column back into the schema. Compaction discards a
// deleted column's values, and its vector reverse mapping entries, once the drop is older than the
// history cutoff, whatever their write time. So a column in the current schema must not stay
// deleted. Only valid for the table's current schema: InsertPackedSchemaForXClusterTarget builds
// a TableInfo from the source's older schema, which can still contain locally dropped columns.
void TableInfo::EraseDeletedColumnsInSchema() {
  std::erase_if(deleted_cols, [this](const DeletedColumn& deleted_col) {
    return schema().find_column_by_id(deleted_col.id) != Schema::kColumnNotFound;
  });
}

Status TableInfo::DoLoadFromPB(Primary primary, const TableInfoPB& pb) {
  table_id = pb.table_id();
  namespace_name = pb.namespace_name();
  namespace_id = pb.namespace_id();
  table_name = pb.table_name();
  table_type = pb.table_type();
  cotable_id = VERIFY_RESULT(ParseCotableId(primary, table_id));
  op_id = OpId::FromPB(pb.op_id());
  hybrid_time = HybridTime::FromPB(pb.hybrid_time());
  pg_table_id = pb.pg_table_id();
  skip_table_tombstone_check = SkipTableTombstoneCheck(pb.skip_table_tombstone_check());

  RETURN_NOT_OK(doc_read_context->LoadFromPB(pb));
  if (pb.has_index_info()) {
    index_info.reset(new IndexInfo(pb.index_info(), hybrid_time));
  }
  index_map->FromPB(pb.indexes());
  schema_version = pb.schema_version();

  if (pb.has_wal_retention_secs()) {
    wal_retention_secs = pb.wal_retention_secs();
  }
  if (pb.has_vector_index_deactivated_ht()) {
    vector_index_deactivated_ht = HybridTime::FromPB(pb.vector_index_deactivated_ht());
  }
  vector_reverse_mapping_repair_pending = pb.vector_reverse_mapping_repair_pending();

  RETURN_NOT_OK(dockv::PartitionSchema::FromPB(pb.partition_schema(), schema(), &partition_schema));

  for (const DeletedColumnPB& deleted_col : pb.deleted_cols()) {
    DeletedColumn col;
    RETURN_NOT_OK(DeletedColumn::FromPB(deleted_col, &col));
    deleted_cols.push_back(col);
  }

  for (const auto& boundary : pb.cdcsdk_schema_version_boundaries()) {
    cdcsdk_schema_version_boundaries.emplace(
        boundary.schema_version(), OpId::FromPB(boundary.op_id()));
  }

  return Status::OK();
}

Result<SchemaVersion> TableInfo::GetSchemaPackingVersion(
    const Schema& schema) const {
  return doc_read_context->schema_packing_storage.GetSchemaPackingVersion(
      table_type, schema);
}

Status TableInfo::MergeSchemaPackings(
    const TableInfoPB& pb, dockv::OverwriteSchemaPacking overwrite) {
  // If we are merging in the case of an out of cluster restore,
  // the schema version should already have been incremented to
  // match the snapshot.
  if (overwrite) {
    LOG_IF_WITH_PREFIX(DFATAL, schema_version < pb.schema_version())
        << "In order to merge schema packings during restore, "
        << "it is expected that schema version be at least "
        << pb.schema_version() << " for table " << table_id
        << " but version is " << schema_version;
  }
  RETURN_NOT_OK(doc_read_context->MergeWithRestored(pb, overwrite));
  VLOG_WITH_PREFIX(1) << Format("After merging schema packings, latest schema version of"
                                "table $0($1) is $2",
                                table_name, table_id, schema_version);

  // After the merge, the latest packing should be in sync with
  // the latest schema.
  const dockv::SchemaPacking& latest_packing = VERIFY_RESULT(
      doc_read_context->schema_packing_storage.GetPacking(schema_version));
  LOG_IF_WITH_PREFIX(
      DFATAL, !latest_packing.SchemaContainsPacking(table_type, doc_read_context->schema()))
      << Format(
             "After merging schema packings during restore, latest schema does not have the same"
             " packing as the corresponding latest packing for table $0, latest packing: $1, "
             "current schema: $2",
             table_id, latest_packing.ToString(), doc_read_context->schema().ToString());
  return Status::OK();
}

void TableInfo::ToPB(TableInfoPB* pb) const {
  pb->set_table_id(table_id);
  pb->set_namespace_name(namespace_name);
  pb->set_namespace_id(namespace_id);
  pb->set_table_name(table_name);
  pb->set_table_type(table_type);

  doc_read_context->ToPB(schema_version, pb);
  if (index_info) {
    index_info->ToPB(pb->mutable_index_info());
  }
  index_map->ToPB(pb->mutable_indexes());
  pb->set_schema_version(schema_version);
  pb->set_wal_retention_secs(wal_retention_secs);

  partition_schema.ToPB(pb->mutable_partition_schema());

  for (const DeletedColumn& deleted_col : deleted_cols) {
    deleted_col.CopyToPB(pb->mutable_deleted_cols()->Add());
  }
  for (const auto& [version, boundary_op_id] : cdcsdk_schema_version_boundaries) {
    auto* boundary = pb->add_cdcsdk_schema_version_boundaries();
    boundary->set_schema_version(version);
    boundary_op_id.ToPB(boundary->mutable_op_id());
  }
  pb->set_hybrid_time(hybrid_time.ToPB());
  op_id.ToPB(pb->mutable_op_id());
  pb->set_pg_table_id(pg_table_id);
  pb->set_skip_table_tombstone_check(skip_table_tombstone_check);
  if (vector_index_deactivated_ht.is_valid()) {
    pb->set_vector_index_deactivated_ht(vector_index_deactivated_ht.ToPB());
  }
  if (vector_reverse_mapping_repair_pending) {
    pb->set_vector_reverse_mapping_repair_pending(true);
  }
}

const Schema& TableInfo::schema() const {
  return doc_read_context->schema();
}

SchemaPtr TableInfo::SharedSchema() const {
  return SchemaPtr(doc_read_context, const_cast<Schema*>(&doc_read_context->schema()));
}

Result<docdb::CompactionSchemaInfo> TableInfo::Packing(
    const TableInfoPtr& self, SchemaVersion schema_version, HybridTime history_cutoff) {
  if (schema_version == docdb::kLatestSchemaVersion) {
    auto min_active_version =
        self->doc_read_context->schema_packing_storage.registry().MinActiveVersion();
    schema_version = self->schema_version;
    if (min_active_version && schema_version > *min_active_version) {
      schema_version = *min_active_version;
    }
  }
  auto packing = self->doc_read_context->schema_packing_storage.GetPacking(schema_version);
  if (!packing.ok()) {
    Status s = STATUS_FORMAT(Corruption, "Cannot find packing with version $0 for table $1 "
                             "(table_id=$2 schema version=$3 cotable_id=$4$5): $6",
                             schema_version,
                             self->table_name,
                             self->table_id,
                             self->schema_version,
                             self->cotable_id,
                             self->schema().has_colocation_id()
                                 ? Format(" colocation_id=$0", self->schema().colocation_id())
                                 : "",
                             packing.status());
    if (VLOG_IS_ON(2)) {
      LOG(INFO) << self->LogPrefix() << "Get packing failed: " << s << ". Failure stack trace: "
                << GetStackTrace();
      // It's important for debugging, make sure all INFO level logs are flushed to log file.
      google::FlushLogFiles(google::INFO);
    }
    return s;
  }
  docdb::ColumnIds deleted_before_history_cutoff;
  for (const auto& deleted_col : self->deleted_cols) {
    if (deleted_col.ht < history_cutoff) {
      deleted_before_history_cutoff.insert(deleted_col.id);
    }
  }
  return docdb::CompactionSchemaInfo {
    .table_type = self->table_type,
    .schema_version = schema_version,
    .schema_packing = SharedField(self, packing.get_ptr()),
    .cotable_id = self->cotable_id,
    .deleted_cols = std::move(deleted_before_history_cutoff),
    .packed_row_version = docdb::PackedRowVersion(
        self->table_type, self->doc_read_context->schema().is_colocated()),
    .table_owns_vector_reverse_mapping =
        self->doc_read_context->schema().table_properties().owns_vector_reverse_mapping(),
    .table_writes_vector_reverse_mapping =
        self->doc_read_context->schema().table_properties().writes_vector_reverse_mapping(),
  };
}

bool TableInfo::TEST_Equals(const TableInfo& lhs, const TableInfo& rhs) {
  return YB_STRUCT_EQUALS(table_id,
                          namespace_name,
                          table_name,
                          table_type,
                          cotable_id,
                          schema_version,
                          deleted_cols,
                          cdcsdk_schema_version_boundaries,
                          wal_retention_secs,
                          vector_index_deactivated_ht,
                          vector_reverse_mapping_repair_pending) &&
         DereferencedEqual(lhs.doc_read_context,
                           rhs.doc_read_context,
                           &docdb::DocReadContext::TEST_Equals) &&
         DereferencedEqual(lhs.index_map,
                           rhs.index_map,
                           IndexMap::TEST_Equals) &&
         DereferencedEqual(lhs.index_info,
                           rhs.index_info,
                           IndexInfo::TEST_Equals) &&
         lhs.partition_schema.Equals(rhs.partition_schema);
}

TableInfoPtr TableInfo::TEST_CreateWithLogPrefix(
    std::string log_prefix,
    std::string table_id,
    std::string namespace_name,
    std::string table_name,
    TableType table_type,
    const Schema& schema,
    dockv::PartitionSchema partition_schema) {
  return std::make_shared<TableInfo>(
      std::move(log_prefix), Primary::kTrue, std::move(table_id), std::move(namespace_name),
      "" /* namespace_id */, std::move(table_name), table_type, schema, qlexpr::IndexMap(),
      std::nullopt /* index_info */, 0 /* schema_version */, partition_schema, OpId{}, HybridTime{},
      "" /* pg_table_id */, tablet::SkipTableTombstoneCheck::kFalse);
}

bool TableInfo::IsVectorIndex() const {
  return index_info && index_info->is_vector_index();
}

bool TableInfo::NeedVectorIndex() const {
  return IsVectorIndex() &&
         index_info->vector_idx_options().idx_type() != PgVectorIndexType::DEPRECATED_DUMMY;
}

MetricAttributeMap TableInfo::CreateMetricAttributeMap() const {
  MetricAttributeMap attrs;
  attrs["table_id"] = table_id;
  attrs["table_name"] = table_name;
  attrs["table_type"] = TableType_Name(table_type);
  attrs["namespace_name"] = namespace_name;
  if (table_type == PGSQL_TABLE_TYPE && !namespace_id.empty()) {
    auto db_oid = GetPgsqlDatabaseOid(namespace_id);
    if (db_oid.ok()) {
      attrs["database_oid"] = std::to_string(*db_oid);
    }
  }
  return attrs;
}

MetricEntityPtr TableInfo::CreateMetricEntity(MetricRegistry* registry) const {
  return METRIC_ENTITY_table.Instantiate(registry, table_id, CreateMetricAttributeMap());
}

Status KvStoreInfo::LoadTablesFromPB(
    const std::string& tablet_log_prefix,
    const google::protobuf::RepeatedPtrField<TableInfoPB>& pbs, const TableId& primary_table_id) {
  tables.clear();
  colocation_to_table.clear();
  for (const auto& table_pb : pbs) {
    TableInfoPtr table_info = VERIFY_RESULT(TableInfo::LoadFromPB(
        tablet_log_prefix, primary_table_id, table_pb));
    tables.emplace(table_info->table_id, table_info);

    const Schema& schema = table_info->schema();
    if (!table_info->primary() && schema.table_properties().is_ysql_catalog_table()) {
      // TODO(#79): when adding for multiple KV-stores per Raft group support - check if we need
      // to set cotable ID.
      table_info->doc_read_context->SetCotableId(table_info->cotable_id);
    }
    if (schema.has_colocation_id()) {
      colocation_to_table.emplace(schema.colocation_id(), table_info);
    }
    VLOG(1) << tablet_log_prefix << "Loaded table " << AsString(table_info);
  }
  return Status::OK();
}

Status KvStoreInfo::LoadFromPB(
    const std::string& tablet_log_prefix,
    const KvStoreInfoPB& pb,
    const TableId& primary_table_id,
    bool local_superblock) {
  kv_store_id = KvStoreId(pb.kv_store_id());
  if (local_superblock) {
    rocksdb_dir = pb.rocksdb_dir();

    tier_paths.clear();
    for (const auto& tp : pb.tier_paths()) {
      tier_paths.push_back({
          .path_id = tp.path_id(),
          .tier    = tp.tier(),
          .path    = tp.path(),
      });
    }
    // Backward compatibility fallback: an old / non-tiered superblock has no tier_paths, so
    // synthesize a single in-memory home entry to guarantee DB::Open always gets at least one
    // db_paths slot. For local superblocks this is upgraded to the full per-disk list (and
    // persisted) in RaftGroupMetadata::LoadFromSuperBlock, which has the FsManager.
    // With tiered storage disabled tier_paths stays empty and RocksDB opens with its default
    // single path, exactly as before the feature existed.
    if (tier_paths.empty() && FLAGS_enable_tiered_storage) {
      tier_paths.push_back({
          .path_id = 0,
          .tier    = kDefaultStorageTier,
          .path    = rocksdb_dir,
      });
    }
    target_tier_path_id = pb.target_tier_path_id();
  }
  target_storage_tier = pb.target_storage_tier();
  lower_bound_key = pb.lower_bound_key();
  upper_bound_key = pb.upper_bound_key();
  rocksdb_parent_data_compacted = pb.rocksdb_parent_data_compacted();
  last_full_compaction_time = pb.last_full_compaction_time();
  split_generation = pb.split_generation();
  if (pb.has_post_split_compaction_file_number_upper_bound()) {
    post_split_compaction_file_number_upper_bound =
        pb.post_split_compaction_file_number_upper_bound();
  } else {
    post_split_compaction_file_number_upper_bound.reset();
  }

  for (const auto& schedule_id : pb.snapshot_schedules()) {
    snapshot_schedules.insert(VERIFY_RESULT(FullyDecodeSnapshotScheduleId(schedule_id)));
  }

  return LoadTablesFromPB(tablet_log_prefix, pb.tables(), primary_table_id);
}

Status KvStoreInfo::MergeWithRestored(
    const KvStoreInfoPB& snapshot_kvstoreinfo, const TableId& primary_table_id, bool colocated,
    dockv::OverwriteSchemaPacking overwrite) {
  lower_bound_key = snapshot_kvstoreinfo.lower_bound_key();
  upper_bound_key = snapshot_kvstoreinfo.upper_bound_key();
  rocksdb_parent_data_compacted = snapshot_kvstoreinfo.rocksdb_parent_data_compacted();
  last_full_compaction_time = snapshot_kvstoreinfo.last_full_compaction_time();
  split_generation = snapshot_kvstoreinfo.split_generation();
  if (snapshot_kvstoreinfo.has_post_split_compaction_file_number_upper_bound()) {
    post_split_compaction_file_number_upper_bound =
        snapshot_kvstoreinfo.post_split_compaction_file_number_upper_bound();
  } else {
    post_split_compaction_file_number_upper_bound.reset();
  }

  return RestoreMissingValuesAndMergeTableSchemaPackings(
      snapshot_kvstoreinfo, primary_table_id, colocated, overwrite);
}

// CREATE INDEX on the restore cluster fills the local vector_idx_options, but the restored chunk
// files were written with the snapshot superblock's:
// - ysql_dump assigns dense DocDB ids and CREATE INDEX records that column id.
// - id is the permanent index id the restored graph files are stored under.
// - hnsw.backend, store_payload and tenant_hash_group_and_range_components come from
//   --vector_index_backend, --vector_index_store_payload and
//   --vector_index_tenant_hash_group_and_range_components; they set the chunk file names, whether
//   each vector carries a ybctid, and the tenant of each vector.
// SetSchema keeps the local index_info, so copy the snapshot options onto the local index,
// matched by colocation id. table_id stays local.
Status RestoreVectorIndexOptions(TableInfo* target, const TableInfoPB& snapshot_table) {
  if (!snapshot_table.index_info().has_vector_idx_options() || !target->IsVectorIndex()) {
    return Status::OK();
  }
  const auto& source_options = snapshot_table.index_info().vector_idx_options();
  std::string diff;
  if (pb_util::ArePBsEqual(target->index_info->vector_idx_options(), source_options, &diff)) {
    return Status::OK();
  }
  LOG(INFO) << "Restoring vector index options for " << target->table_id << ": " << diff;
  IndexInfoPB index_info_pb;
  target->index_info->ToPB(&index_info_pb);
  *index_info_pb.mutable_vector_idx_options() = source_options;
  target->index_info = std::make_unique<qlexpr::IndexInfo>(index_info_pb, target->hybrid_time);
  target->doc_read_context->vector_idx_options = source_options;
  return Status::OK();
}

Status KvStoreInfo::RestoreMissingValuesAndMergeTableSchemaPackings(
    const KvStoreInfoPB& snapshot_kvstoreinfo, const TableId& primary_table_id, bool colocated,
    dockv::OverwriteSchemaPacking overwrite) {
  if (!colocated) {
    RSTATUS_DCHECK_GE(
        snapshot_kvstoreinfo.tables_size(), 1, Corruption, "Unexpected snapshot tables count");
    const TableInfoPB* primary_table_info = nullptr;
    for (const auto& table_info : snapshot_kvstoreinfo.tables()) {
      if (table_info.index_info().has_vector_idx_options()) {
        continue;
      }
      RSTATUS_DCHECK(
          !primary_table_info, Corruption,
          "Only vector indexes could be colocated to the non colocated table");
      primary_table_info = &table_info;
    }
    RSTATUS_DCHECK(primary_table_info != nullptr, Corruption, "Primary table info is missing");
    RSTATUS_DCHECK_GE(tables.size(), 1ULL, Corruption, "Unexpected restored tables count");
    for (const auto& [table_id, table_info] : tables) {
      if (table_id == primary_table_id) {
        RETURN_NOT_OK(table_info->MergeSchemaPackings(*primary_table_info, overwrite));
        if (overwrite) {
          table_info->doc_read_context->mutable_schema()->UpdateMissingValuesFrom(
              primary_table_info->schema().columns());
        }
        continue;
      }
      RSTATUS_DCHECK(
          table_info->IsVectorIndex(), Corruption,
          "Only vector indexes could be colocated to the non colocated table: $0",
          table_info->ToString());
    }
    if (overwrite) {
      for (const auto& snapshot_table : snapshot_kvstoreinfo.tables()) {
        if (!snapshot_table.index_info().has_vector_idx_options()) {
          continue;
        }
        const auto& snapshot_schema = snapshot_table.schema();
        SCHECK(
            snapshot_schema.has_colocated_table_id() &&
                snapshot_schema.colocated_table_id().has_colocation_id(),
            Corruption, "Snapshot vector index $0 has no colocation id",
            snapshot_table.table_name());
        const auto colocation_id = snapshot_schema.colocated_table_id().colocation_id();
        auto it = colocation_to_table.find(colocation_id);
        if (it == colocation_to_table.end()) {
          // The dump does not recreate an invalid index, or one dropped while a snapshot schedule
          // still retained the tablet. The superblock still lists it.
          LOG(WARNING) << "No local table for snapshot vector index " << snapshot_table.table_name()
                       << " colocation id " << colocation_id;
          continue;
        }
        RETURN_NOT_OK(RestoreVectorIndexOptions(it->second.get(), snapshot_table));
      }
      // A local vector index with no snapshot entry, e.g. one created after the snapshot and kept
      // by an in-place restore, gets no restored storage. If it was open, the restore wiped its
      // storage, so it reopens empty and is backfilled after the restore.
    }
    return Status::OK();
  }

  for (const auto& snapshot_table_pb : snapshot_kvstoreinfo.tables()) {
    TableInfo* target_table = VERIFY_RESULT(FindMatchingTable(snapshot_table_pb, primary_table_id));
    if (target_table == nullptr) {
      continue;
    }
    auto schema = target_table->doc_read_context->mutable_schema();
    if (overwrite) {
      schema->UpdateMissingValuesFrom(snapshot_table_pb.schema().columns());
    }
    RETURN_NOT_OK(target_table->MergeSchemaPackings(snapshot_table_pb, overwrite));
    if (overwrite) {
      RETURN_NOT_OK(RestoreVectorIndexOptions(target_table, snapshot_table_pb));
    }
  }
  return Status::OK();
}

Result<TableInfo*> KvStoreInfo::FindMatchingTable(
    const TableInfoPB& snapshot_table, const TableId& primary_table_id) {
  const auto snapshot_table_id = snapshot_table.table_id();
  if (IsColocationParentTableId(snapshot_table_id)) {
    auto table_it = tables.find(primary_table_id);
    SCHECK(
        table_it != tables.end(), Corruption,
        Format("Cannot find parent table with id $0 of a colocated tablet", primary_table_id));
    return table_it->second.get();
  }
  const auto& schema = snapshot_table.schema();
  SCHECK(
      schema.has_colocated_table_id() && schema.colocated_table_id().has_colocation_id(),
      Corruption,
      Format(
          "Missing colocation id on the colocated table $0 from the snapshot", snapshot_table_id));

  const auto& colocation_id = schema.colocated_table_id().colocation_id();
  auto table_it = colocation_to_table.find(colocation_id);
  if (table_it == colocation_to_table.end()) {
    // Backups made prior to 29681f579760703663cdcbd2abbfe4c9eb6e533c will not include colocation
    // ids for partitioned tables on colocated tablets in the YSQL dump. To gracefully handle tables
    // in such backups we need to tolerate failed matches.
    LOG(WARNING) << Format(
        "Skipping schema merging for snapshot table $0 with colocation id $1 because a "
        "matching colocation id cannot be found",
        snapshot_table.table_name(),
        snapshot_table.schema().colocated_table_id().colocation_id());
    return nullptr;
  }

  // Sanity check: the same table should have same TableInfo in both tables and colocation_to_table.
  auto& local_table = table_it->second;
  auto tables_it = tables.find(local_table->table_id);
  RSTATUS_DCHECK(
      tables_it != tables.end(), NotFound,
      Format("Table $0 not found in tables map", local_table->table_id));
  RSTATUS_DCHECK(
      tables_it->second.get() == table_it->second.get(), Corruption,
      Format("Table $0 has different TableInfos in tables and colocation_to_table: $1 vs $2",
             local_table->table_id, tables_it->second, table_it->second));
  return table_it->second.get();
}

void KvStoreInfo::ToPB(const TableId& primary_table_id, KvStoreInfoPB* pb) const {
  pb->set_kv_store_id(kv_store_id.ToString());
  pb->set_rocksdb_dir(rocksdb_dir);

  pb->clear_tier_paths();
  for (const auto& tp : tier_paths) {
    auto* tppb = pb->add_tier_paths();
    tppb->set_path_id(tp.path_id);
    tppb->set_tier(tp.tier);
    tppb->set_path(tp.path);
  }
  if (target_storage_tier.empty()) {
    pb->clear_target_storage_tier();
  } else {
    pb->set_target_storage_tier(target_storage_tier);
  }
  pb->set_target_tier_path_id(target_tier_path_id);
  if (lower_bound_key.empty()) {
    pb->clear_lower_bound_key();
  } else {
    pb->set_lower_bound_key(lower_bound_key);
  }
  if (upper_bound_key.empty()) {
    pb->clear_upper_bound_key();
  } else {
    pb->set_upper_bound_key(upper_bound_key);
  }
  pb->set_rocksdb_parent_data_compacted(rocksdb_parent_data_compacted);
  pb->set_split_generation(split_generation);
  pb->set_last_full_compaction_time(last_full_compaction_time);
  if (post_split_compaction_file_number_upper_bound.has_value()) {
    pb->set_post_split_compaction_file_number_upper_bound(
        *post_split_compaction_file_number_upper_bound);
  } else {
    pb->clear_post_split_compaction_file_number_upper_bound();
  }

  // Putting primary table first, then all other tables.
  pb->mutable_tables()->Reserve(narrow_cast<int>(tables.size() + 1));
  const auto& it = tables.find(primary_table_id);
  if (it != tables.end()) {
    it->second->ToPB(pb->add_tables());
  }
  for (const auto& [id, table_info] : tables) {
    if (id != primary_table_id) {
      table_info->ToPB(pb->add_tables());
    }
  }

  for (const auto& schedule_id : snapshot_schedules) {
    pb->add_snapshot_schedules(schedule_id.data(), schedule_id.size());
  }
}

void KvStoreInfo::UpdateColocationMap(const TableInfoPtr& table_info) {
  auto colocation_id = table_info->schema().colocation_id();
  if (colocation_id) {
    colocation_to_table.emplace(colocation_id, table_info);
    VLOG(1) << table_info->LogPrefix() << Format("Updated colocation map: $0 -> {$1}",
                                                 colocation_id, table_info);
  }
}

// TODO(pscompact): do we need to update this for file number upper bound?
bool KvStoreInfo::TEST_Equals(const KvStoreInfo& lhs, const KvStoreInfo& rhs) {
  auto eq = [](const auto& lhs, const auto& rhs) {
    return DereferencedEqual(lhs, rhs, TableInfo::TEST_Equals);
  };
  return YB_STRUCT_EQUALS(kv_store_id,
                          rocksdb_dir,
                          tier_paths,
                          target_storage_tier,
                          target_tier_path_id,
                          lower_bound_key,
                          upper_bound_key,
                          rocksdb_parent_data_compacted,
                          split_generation,
                          snapshot_schedules) &&
         MapsEqual(lhs.tables, rhs.tables, eq) &&
         MapsEqual(lhs.colocation_to_table, rhs.colocation_to_table, eq);
}

// ============================================================================
std::string GetDataRootFromTabletDir(const std::string& tablet_rocksdb_dir) {
  return DirName(DirName(DirName(tablet_rocksdb_dir)));
}

namespace {

constexpr size_t kMaxTierPaths = 32;

// Builds the db_paths list for a tablet. Slot 0 is the home dir.
std::vector<TierPathInfo> BuildTierPaths(
    FsManager* fs_manager, const std::string& home_rocksdb_dir) {
  // home_rocksdb_dir == <data_root>/rocksdb/table-X/tablet-Y  (3 levels under the data root).
  const std::string home_data_root = GetDataRootFromTabletDir(home_rocksdb_dir);
  // Relative suffix shared by every slot, e.g. "rocksdb/table-X/tablet-Y".
  std::string rel_suffix;
  // safety check: home_rocksdb_dir should be a subdirectory of home_data_root
  if (home_rocksdb_dir.size() > home_data_root.size() + 1) {
    rel_suffix = home_rocksdb_dir.substr(home_data_root.size() + 1);
  }

  const auto& roots_by_tier = fs_manager->GetDataRootsByTier();

  // Identify the home tier by finding which tier's roots contain home_data_root.
  std::string home_tier(kDefaultStorageTier);
  for (const auto& [tier, roots] : roots_by_tier) {
    if (std::find(roots.begin(), roots.end(), home_data_root) != roots.end()) {
      home_tier = tier;
      break;
    }
  }

  std::vector<TierPathInfo> result;
  result.push_back({.path_id = 0, .tier = home_tier, .path = home_rocksdb_dir});

  // Add a slot for every other data root on this node (all tiers, all disks within a tier).
  uint32_t next_path_id = 1;
  for (const auto& [tier, roots] : roots_by_tier) {  // std::map -> sorted tier-label order
    for (const auto& root : roots) {                 // --fs_data_dirs order within a tier
      if (root == home_data_root) {
        continue;  // already recorded as path_id 0
      }
      if (result.size() >= kMaxTierPaths) {
        LOG(DFATAL) << "Number of data roots exceeds the maximum of " << kMaxTierPaths
                    << " RocksDB paths; disk " << root << " will not be usable by tablet "
                    << home_rocksdb_dir;
        return result;
      }
      result.push_back({
          .path_id = next_path_id++,
          .tier    = tier,
          .path    = rel_suffix.empty() ? root : JoinPathSegments(root, rel_suffix),
      });
    }
  }
  return result;
}

}  // namespace

Result<RaftGroupMetadataPtr> RaftGroupMetadata::CreateNew(
    const RaftGroupMetadataData& data, const std::string& data_root_dir,
    const std::string& wal_root_dir) {
  auto* fs_manager = data.fs_manager;
  // Verify that no existing Raft group exists with the same ID.
  if (fs_manager->LookupTablet(data.raft_group_id)) {
    return STATUS(AlreadyPresent, "Raft group already exists", data.raft_group_id);
  }

  auto wal_top_dir = wal_root_dir;
  auto data_top_dir = data_root_dir;
  // Use first dirs if the indices are not explicitly passed in.
  // Master don't pass dirs for SysCatalog.
  if (data_root_dir.empty()) {
    auto data_root_dirs = fs_manager->GetDataRootDirs();
    CHECK(!data_root_dirs.empty()) << "No data root directories found";
    data_top_dir = data_root_dirs[0];
  }

  if (wal_root_dir.empty()) {
    auto wal_root_dirs = fs_manager->GetWalRootDirs();
    CHECK(!wal_root_dirs.empty()) << "No wal root directories found";
    wal_top_dir = wal_root_dirs[0];
  }

  const string table_dir_name = Format("table-$0", data.table_info->table_id);
  const string tablet_dir_name = MakeTabletDirName(data.raft_group_id);
  const string wal_dir = JoinPathSegments(wal_top_dir, table_dir_name, tablet_dir_name);
  const string rocksdb_dir = JoinPathSegments(
      data_top_dir, FsManager::kRocksDBDirName, table_dir_name, tablet_dir_name);

  RaftGroupMetadataPtr ret(new RaftGroupMetadata(data, rocksdb_dir, wal_dir));
  if (FLAGS_enable_tiered_storage) {
    ret->kv_store_.tier_paths = BuildTierPaths(fs_manager, rocksdb_dir);
    ret->kv_store_.target_storage_tier = data.target_storage_tier;
  } else if (!data.target_storage_tier.empty()) {
    LOG(WARNING) << "Ignoring target storage tier \"" << data.target_storage_tier
                 << "\" for tablet " << data.raft_group_id
                 << " because tiered storage is disabled (--enable_tiered_storage=false)";
  }
  ret->kv_store_.target_tier_path_id = 0;
  RETURN_NOT_OK(ret->Flush());
  return ret;
}

Result<RaftGroupMetadataPtr> RaftGroupMetadata::Load(
    FsManager* fs_manager, const RaftGroupId& raft_group_id) {
  RaftGroupMetadataPtr ret(new RaftGroupMetadata(fs_manager, raft_group_id));
  RETURN_NOT_OK(ret->LoadFromDisk());
  return ret;
}

Result<RaftGroupMetadataPtr> RaftGroupMetadata::LoadFromPath(
    FsManager* fs_manager, const std::string& path) {
  RaftGroupMetadataPtr ret(new RaftGroupMetadata(fs_manager, ""));
  RETURN_NOT_OK(ret->LoadFromDisk(path));
  return ret;
}

Result<RaftGroupMetadataPtr> RaftGroupMetadata::TEST_LoadOrCreate(
    const RaftGroupMetadataData& data) {
  if (data.fs_manager->LookupTablet(data.raft_group_id)) {
    auto metadata = Load(data.fs_manager, data.raft_group_id);
    if (metadata.ok()) {
      if (!(**metadata).schema()->Equals(data.table_info->schema())) {
        return STATUS_FORMAT(
            Corruption, "Schema on disk ($0) does not match expected schema ($1)",
            *(*metadata)->schema(), data.table_info->schema());
      }
      return *metadata;
    }
    return metadata.status();
  }
  string data_root_dir = data.fs_manager->GetDataRootDirs()[0];
  data.fs_manager->SetTabletPathByDataPath(data.raft_group_id, data_root_dir);
  return CreateNew(data, data_root_dir);
}

template <class TablesMap>
Status MakeTableNotFound(TableIdView table_id, const RaftGroupId& raft_group_id,
                         const TablesMap& tables, const char* file_name, int line_number) {
  std::string table_name = "<unknown_table_name>";
  if (!table_id.empty()) {
    const auto iter = tables.find(table_id);
    if (iter != tables.end()) {
      table_name = iter->second->table_name;
    }
  }
  std::ostringstream string_stream;
  string_stream << "Table " << table_name << " (" << table_id << ") not found in Raft group "
      << raft_group_id;
  std::string msg = string_stream.str();
#ifndef NDEBUG
  // This very large message should be logged instead of being appended to STATUS.
  std::string suffix = Format(". Tables: $0.", tables);
  VLOG(1) << msg << suffix;
#endif
  return Status(Status::kNotFound, file_name, line_number, msg);
}

#define RETURN_TABLE_NOT_FOUND(table_id, tables) \
    return MakeTableNotFound((table_id), raft_group_id_, (tables), __FILE__, __LINE__)

Status MakeColocatedTableNotFound(
    ColocationId colocation_id, const RaftGroupId& raft_group_id) {
  std::ostringstream string_stream;
  string_stream << "Table with colocation id " << colocation_id << " not found in Raft group "
                << raft_group_id;
  std::string msg = string_stream.str();
  return STATUS(NotFound, msg);
}

Result<TableInfoPtr> RaftGroupMetadata::GetTableInfo(TableIdView table_id) const {
  std::lock_guard lock(data_mutex_);
  return GetTableInfoUnlocked(table_id);
}

bool RaftGroupMetadata::HasTable(const TableId& table_id) const {
  std::lock_guard lock(data_mutex_);
  return kv_store_.tables.contains(table_id);
}

Result<TableInfoPtr> RaftGroupMetadata::GetTableInfoUnlocked(TableIdView table_id) const {
  const auto& tables = kv_store_.tables;

  const auto& id = !table_id.empty() ? table_id : primary_table_id_;
  const auto iter = tables.find(id);
  if (iter == tables.end()) {
    RETURN_TABLE_NOT_FOUND(table_id, tables);
  }
  return iter->second;
}

std::vector<TableInfoPtr> RaftGroupMetadata::GetColocatedTableInfos() const {
  std::vector<TableInfoPtr> table_infos;
  {
    std::lock_guard lock(data_mutex_);
    for (const auto& [_, table_info] : kv_store_.colocation_to_table) {
      DCHECK(table_info->schema().has_colocation_id());
      table_infos.push_back(table_info);
    }
  }
  return table_infos;
}

Result<TableInfoPtr> RaftGroupMetadata::GetTableInfoUnlocked(ColocationId colocation_id) const {
  if (colocation_id == kColocationIdNotSet) {
    return GetTableInfoUnlocked(primary_table_id_);
  }

  const auto& colocation_to_table = kv_store_.colocation_to_table;
  const auto iter = colocation_to_table.find(colocation_id);
  if (iter == colocation_to_table.end()) {
    return MakeColocatedTableNotFound(colocation_id, raft_group_id_);
  }
  return iter->second;
}

Result<TableInfoPtr> RaftGroupMetadata::GetTableInfo(ColocationId colocation_id) const {
  std::lock_guard lock(data_mutex_);
  return GetTableInfoUnlocked(colocation_id);
}

void RaftGroupMetadata::TEST_SetTierPaths(std::vector<TierPathInfo> paths) {
  std::lock_guard lock(data_mutex_);
  kv_store_.tier_paths = std::move(paths);
}

std::string RaftGroupMetadata::target_storage_tier() const {
  std::lock_guard lock(data_mutex_);
  return kv_store_.target_storage_tier;
}

uint32_t RaftGroupMetadata::target_tier_path_id() const {
  std::lock_guard lock(data_mutex_);
  return kv_store_.target_tier_path_id;
}

Status RaftGroupMetadata::SetTargetTier(const std::string& target_tier, uint32_t target_path_id) {
  {
    std::lock_guard lock(data_mutex_);
    kv_store_.target_storage_tier = target_tier;
    kv_store_.target_tier_path_id = target_path_id;
  }
  return Flush();
}

Status RaftGroupMetadata::ClearTargetTierPathId() {
  {
    std::lock_guard lock(data_mutex_);
    kv_store_.target_tier_path_id = 0;
  }
  return Flush();
}

Status RaftGroupMetadata::DeleteTabletData(TabletDataState delete_type,
                                           const OpId& last_logged_opid) {
  CHECK(delete_type == TABLET_DATA_DELETED ||
        delete_type == TABLET_DATA_TOMBSTONED)
      << "DeleteTabletData() called with unsupported delete_type on tablet "
      << raft_group_id_ << ": " << TabletDataState_Name(delete_type)
      << " (" << delete_type << ")";

  // First add all of our blocks to the orphan list
  // and clear our rowsets. This serves to erase all the data.
  //
  // We also set the state in our persisted metadata to indicate that
  // we have been deleted.
  {
    std::lock_guard lock(data_mutex_);
    tablet_data_state_ = delete_type;
    if (!last_logged_opid.empty()) {
      tombstone_last_logged_opid_ = last_logged_opid;
    }
    // The data this generation protected is gone with the DBs; a tombstoned peer keeps its
    // superblock, and a lingering active record would hold a retention barrier (and report a
    // stuck one) for data that no longer exists.
    index_backfill_ordering_generation_ = IndexBackfillOrderingGeneration();
    NotifyIndexBackfillOrderingGenerationListenerUnlocked();
  }

  rocksdb::Options rocksdb_options;
  TabletOptions tablet_options;
  docdb::InitRocksDBOptionsWithoutTableFactory(
      &rocksdb_options, log_prefix_, raft_group_id_, nullptr /* statistics */, tablet_options);

  // Tiered storage: the regular DB may have SSTs spread across several disks (tier_paths). Mirror
  // the open path by handing DestroyDB the full db_paths so its cleanup removes SST files under
  // every tier root.
  const auto tier_paths_copy = tier_paths();
  for (const auto& tp : tier_paths_copy) {
    rocksdb_options.db_paths.emplace_back(tp.path, std::numeric_limits<uint64_t>::max());
  }

  const auto& rocksdb_dir = this->rocksdb_dir();
  LOG_WITH_PREFIX(INFO) << "Destroying regular db at: " << rocksdb_dir;
  auto status = DestroyDB(rocksdb_dir, rocksdb_options);

  if (!status.ok()) {
    LOG_WITH_PREFIX(WARNING)
        << "Failed to destroy regular DB at: " << rocksdb_dir << ": " << status;
  } else {
    LOG_WITH_PREFIX(INFO) << "Successfully destroyed regular DB at: " << rocksdb_dir;
  }

  if (fs_manager_->env()->FileExists(rocksdb_dir)) {
    auto s = fs_manager_->env()->DeleteRecursively(rocksdb_dir);
    LOG_IF_WITH_PREFIX(WARNING, !s.ok())
        << "Unable to delete rocksdb data directory " << rocksdb_dir;
  }

  // Remove the per-tablet subtree on every non-home tier disk.
  for (const auto& tp : tier_paths_copy) {
    if (tp.path == rocksdb_dir) {
      continue;
    }
    if (fs_manager_->env()->FileExists(tp.path)) {
      auto s = fs_manager_->env()->DeleteRecursively(tp.path);
      if (s.ok()) {
        LOG_WITH_PREFIX(INFO) << "Successfully destroyed tiered rocksdb dir at: " << tp.path;
      } else {
        LOG_IF_WITH_PREFIX(WARNING, !s.ok())
            << "Unable to delete tiered rocksdb data directory " << tp.path << ": " << s;
      }
    }
  }

  const auto intents_dir = this->intents_rocksdb_dir();
  if (fs_manager_->env()->FileExists(intents_dir)) {
    status = rocksdb::DestroyDB(intents_dir, rocksdb_options);

    if (!status.ok()) {
      LOG_WITH_PREFIX(DFATAL) << "Failed to destroy provisional records DB at: " << intents_dir
                              << ": " << status;
    } else {
      LOG_WITH_PREFIX(INFO) << "Successfully destroyed provisional records DB at: " << intents_dir;
    }
  }

  if (fs_manager_->env()->FileExists(intents_dir)) {
    auto s = fs_manager_->env()->DeleteRecursively(intents_dir);
    LOG_IF_WITH_PREFIX(WARNING, !s.ok()) << "Unable to delete intents directory " << intents_dir;
  }

  for (const auto& storage_dir : vector_index_dirs()) {
    auto status = fs_manager_->env()->DeleteRecursively(storage_dir);
    if (status.ok()) {
      LOG_WITH_PREFIX(INFO) << "Successfully destroyed vector index storage at: " << storage_dir;
    } else {
      LOG_WITH_PREFIX(DFATAL)
          << "Failed to destroy vector index storage at: " << storage_dir  << ": " << status;
    }
  }

  // TODO(tsplit): decide what to do with snapshots for split tablets that we delete after split.
  // As for now, snapshots will be deleted as well.
  const auto snapshots_dir = this->snapshots_dir();
  if (fs_manager_->env()->FileExists(snapshots_dir)) {
    auto s = fs_manager_->env()->DeleteRecursively(snapshots_dir);
    LOG_IF_WITH_PREFIX(WARNING, !s.ok())
        << "Unable to delete snapshots directory " << snapshots_dir;
  }

  // Flushing will sync the new tablet_data_state_ to disk and will now also
  // delete all the data.
  RETURN_NOT_OK(Flush());

  // Re-sync to disk one more time.
  // This call will typically re-sync with an empty orphaned blocks list
  // (unless deleting any orphans failed during the last Flush()), so that we
  // don't try to re-delete the deleted orphaned blocks on every startup.
  return Flush();
}

bool RaftGroupMetadata::IsTombstonedWithNoRocksDBData() const {
  std::lock_guard lock(data_mutex_);
  const auto& rocksdb_dir = kv_store_.rocksdb_dir;
  const auto intents_dir = docdb::GetStorageDir(rocksdb_dir, docdb::kIntentsDirName);
  return tablet_data_state_ == TABLET_DATA_TOMBSTONED &&
      !fs_manager_->env()->FileExists(rocksdb_dir) &&
      !fs_manager_->env()->FileExists(intents_dir);
}

Status RaftGroupMetadata::DeleteSuperBlock() {
  std::lock_guard lock(data_mutex_);
  if (tablet_data_state_ != TABLET_DATA_DELETED) {
    return STATUS(IllegalState,
        Format("Tablet $0 is not in TABLET_DATA_DELETED state. "
               "Call DeleteTabletData(TABLET_DATA_DELETED) first. "
               "Tablet data state: $1 ($2)",
               raft_group_id_,
               TabletDataState_Name(tablet_data_state_),
               tablet_data_state_));
  }

  string path = VERIFY_RESULT(FilePath());
  RETURN_NOT_OK_PREPEND(fs_manager_->env()->DeleteFile(path),
                        "Unable to delete superblock for Raft group " + raft_group_id_);
  return Status::OK();
}

RaftGroupMetadata::RaftGroupMetadata(
    const RaftGroupMetadataData& data, const std::string& data_dir, const std::string& wal_dir)
    : state_(kNotWrittenYet),
      raft_group_id_(data.raft_group_id),
      partition_(std::make_shared<Partition>(data.partition)),
      primary_table_id_(data.table_info->table_id),
      kv_store_(KvStoreId(raft_group_id_), data_dir, data.snapshot_schedules),
      fs_manager_(data.fs_manager),
      wal_dir_(wal_dir),
      tablet_data_state_(data.tablet_data_state),
      colocated_(data.colocated),
      cdc_min_replicated_index_(std::numeric_limits<int64_t>::max()),
      cdc_sdk_min_checkpoint_op_id_(OpId::Invalid()),
      cdc_sdk_safe_time_(HybridTime::kInvalid),
      log_prefix_(consensus::MakeTabletLogPrefix(raft_group_id_, fs_manager_->uuid())),
      hosted_services_(data.hosted_services) {
  CHECK(data.table_info->schema().has_column_ids());
  CHECK_GT(data.table_info->schema().num_key_columns(), 0);
  kv_store_.tables.emplace(primary_table_id_, data.table_info);
  kv_store_.UpdateColocationMap(data.table_info);
  for (const auto& colocated_table : data.colocated_tables_infos) {
    kv_store_.tables.emplace(colocated_table->table_id, colocated_table);
    kv_store_.UpdateColocationMap(colocated_table);
  }
  if (FLAGS_TEST_invalidate_last_change_metadata_op) {
    last_applied_change_metadata_op_id_ = OpId::Invalid();
  } else {
    last_applied_change_metadata_op_id_ = OpId::Min();
  }
}

RaftGroupMetadata::~RaftGroupMetadata() {
}

RaftGroupMetadata::RaftGroupMetadata(FsManager* fs_manager, const RaftGroupId& raft_group_id)
    : state_(kNotLoadedYet),
      raft_group_id_(std::move(raft_group_id)),
      kv_store_(KvStoreId(raft_group_id_)),
      fs_manager_(fs_manager),
      log_prefix_(consensus::MakeTabletLogPrefix(raft_group_id_, fs_manager_->uuid())) {
}

Status RaftGroupMetadata::LoadFromDisk(const std::string& path) {
  TRACE_EVENT1("raft_group", "RaftGroupMetadata::LoadFromDisk",
               "raft_group_id", raft_group_id_);

  CHECK_EQ(state_, kNotLoadedYet);

  RaftGroupReplicaSuperBlockPB superblock;
  RETURN_NOT_OK(ReadSuperBlockFromDisk(&superblock, path));
  RETURN_NOT_OK_PREPEND(LoadFromSuperBlock(superblock, /* local_superblock = */ true),
                        "Failed to load data from superblock protobuf");
  state_ = kInitialized;
  return Status::OK();
}

Status RaftGroupMetadata::LoadFromSuperBlock(const RaftGroupReplicaSuperBlockPB& superblock,
                                             bool local_superblock) {
  if (!superblock.has_kv_store()) {
    // Backward compatibility for tablet=KV-store=raft-group.
    RaftGroupReplicaSuperBlockPB superblock_migrated(superblock);
    RETURN_NOT_OK(MigrateSuperblock(&superblock_migrated));
    RETURN_NOT_OK(LoadFromSuperBlock(superblock_migrated, local_superblock));
    return Flush();
  }

  VLOG_WITH_PREFIX(2) << "Loading RaftGroupMetadata from SuperBlockPB:" << std::endl
                      << superblock.DebugString();

  // Set when an old (pre-tiered-storage) superblock is upgraded in-memory below; the upgraded
  // tier_paths are persisted via Flush() after the lock is released.
  bool migrated_tier_paths = false;

  {
    std::lock_guard lock(data_mutex_);

    // Verify that the Raft group id matches with the one in the protobuf.
    if (!raft_group_id_.empty() && superblock.raft_group_id() != raft_group_id_) {
      return STATUS(Corruption, "Expected id=" + raft_group_id_ +
                                " found " + superblock.raft_group_id(),
                                superblock.DebugString());
    }
    Partition partition;
    Partition::FromPB(superblock.partition(), &partition);
    partition_ = std::make_shared<Partition>(partition);
    primary_table_id_ = superblock.primary_table_id();
    colocated_ = superblock.colocated();

    RETURN_NOT_OK(kv_store_.LoadFromPB(
        log_prefix_, superblock.kv_store(), primary_table_id_, local_superblock));

    // Superblock upgrade: a pre-tiered-storage superblock has no tier_paths (LoadFromPB above only
    // synthesized a single in-memory home entry). Rebuild the full per-disk pin list for this node
    // via BuildTierPaths so an existing tablet can participate in tiered storage after a binary
    // upgrade, and persist it (Flush() below) so this runs once rather than on every restart.
    if (FLAGS_enable_tiered_storage && local_superblock && !raft_group_id_.empty() &&
        superblock.kv_store().tier_paths_size() == 0 &&
        fs_manager_ != nullptr && !kv_store_.rocksdb_dir.empty()) {
      kv_store_.tier_paths = BuildTierPaths(fs_manager_, kv_store_.rocksdb_dir);
      migrated_tier_paths = true;
    }

    wal_dir_ = superblock.wal_dir();
    tablet_data_state_ = superblock.tablet_data_state();

    if (superblock.has_tombstone_last_logged_opid()) {
      tombstone_last_logged_opid_ = OpId::FromPB(superblock.tombstone_last_logged_opid());
    } else {
      tombstone_last_logged_opid_ = OpId();
    }
    cdc_min_replicated_index_ = superblock.cdc_min_replicated_index();

    if (superblock.has_cdc_sdk_min_checkpoint_op_id()) {
      auto cdc_sdk_checkpoint = OpId::FromPB(superblock.cdc_sdk_min_checkpoint_op_id());
      if (cdc_sdk_checkpoint == OpId() && (!superblock.has_is_under_cdc_sdk_replication() ||
                                           !superblock.is_under_cdc_sdk_replication())) {
        // This indiactes that 'cdc_sdk_min_checkpoint_op_id' has been set to 0.0 during a prior
        // upgrade even without CDC running. Hence we reset it to -1.-1.
        LOG_WITH_PREFIX(WARNING) << "Setting cdc_sdk_min_checkpoint_op_id_ to OpId::Invalid(), "
                                    "since 'is_under_cdc_sdk_replication' is not set";
        cdc_sdk_min_checkpoint_op_id_ = OpId::Invalid();
      } else {
        cdc_sdk_min_checkpoint_op_id_ = cdc_sdk_checkpoint;
        is_under_cdc_sdk_replication_ = superblock.is_under_cdc_sdk_replication();
      }
    } else {
      // If a cluster is upgraded from any version lesser than 2.14, 'cdc_sdk_min_checkpoint_op_id'
      // would be absent from the superblock, and we need to set 'cdc_sdk_min_checkpoint_op_id_' to
      // OpId::Invalid() as this indicates that there are no active CDC streams on this tablet.
      cdc_sdk_min_checkpoint_op_id_ = OpId::Invalid();
    }

    cdc_sdk_safe_time_ = HybridTime::FromPB(superblock.cdc_sdk_safe_time());
    if (superblock.has_index_backfill_ordering_generation()) {
      const auto& generation_pb = superblock.index_backfill_ordering_generation();
      index_backfill_ordering_generation_ = IndexBackfillOrderingGeneration {
          .active = generation_pb.active(),
          .table_id = generation_pb.table_id(),
          .base_op_index = generation_pb.base_op_index(),
          .retention_barrier_ht = HybridTime::FromPB(generation_pb.retention_barrier_ht()),
          .backfill_read_ht = HybridTime::FromPB(generation_pb.backfill_read_ht()),
          .write_id_floor_version = generation_pb.write_id_floor_version(),
          .released_marked_write_watermark = generation_pb.released_marked_write_watermark(),
      };
    } else {
      // LoadFromSuperBlock also runs on existing metadata (e.g. remote-bootstrap superblock
      // replacement), so an absent field must clear any previous generation.
      index_backfill_ordering_generation_ = IndexBackfillOrderingGeneration();
    }
    // Same reason: on a superblock replacement the listener (the tserver's generation
    // registry) is already installed and must see the loaded state.
    NotifyIndexBackfillOrderingGenerationListenerUnlocked();
    is_under_xcluster_replication_ = superblock.is_under_xcluster_replication();
    hidden_ = superblock.hidden();
    auto restoration_hybrid_time = HybridTime::FromPB(superblock.restoration_hybrid_time());
    if (restoration_hybrid_time) {
      restoration_hybrid_time_ = restoration_hybrid_time;
    }

    if (superblock.has_split_op_id()) {
      split_op_id_ = OpId::FromPB(superblock.split_op_id());
      split_child_tablet_ids_.assign(
          superblock.split_child_tablet_ids().begin(), superblock.split_child_tablet_ids().end());
    }

    last_attempted_clone_seq_no_ = superblock.last_attempted_clone_seq_no();

    if (!superblock.active_restorations().empty()) {
      active_restorations_.reserve(superblock.active_restorations().size());
      for (const auto& id : superblock.active_restorations()) {
        active_restorations_.push_back(VERIFY_RESULT(FullyDecodeTxnSnapshotRestorationId(id)));
      }
    }

    if (!superblock.hosted_stateful_services().empty()) {
      hosted_services_.clear();
      hosted_services_.reserve(superblock.hosted_stateful_services().size());
      for (auto& service_kind : superblock.hosted_stateful_services()) {
        hosted_services_.insert((StatefulServiceKind)service_kind);
      }
    }
    // If new code is reading old data then this field won't exist. In such cases,
    // we start with an invalid value of -1.-1.
    if (superblock.has_last_flushed_change_metadata_op_id()) {
      last_flushed_change_metadata_op_id_ =
          OpId::FromPB(superblock.last_flushed_change_metadata_op_id());
    } else {
      last_flushed_change_metadata_op_id_ = OpId::Invalid();
    }

    last_applied_change_metadata_op_id_ = last_flushed_change_metadata_op_id_;
  }

  if (migrated_tier_paths) {
    LOG_WITH_PREFIX(INFO)
        << "Upgraded pre-tiered-storage superblock: populated tier_paths with "
        << kv_store_.tier_paths.size() << " node disk(s); flushing to persist.";
    RETURN_NOT_OK_PREPEND(Flush(), "Failed to flush superblock after tier_paths upgrade");
  }

  return Status::OK();
}

Status RaftGroupMetadata::Flush(OnlyIfDirty only_if_dirty) {
  TRACE_EVENT1("raft_group", "RaftGroupMetadata::Flush",
               "raft_group_id", raft_group_id_);

  MutexLock l_flush(flush_lock_);
  RaftGroupReplicaSuperBlockPB pb;
  OpId last_applied_change_metadata_op_id;
  {
    std::lock_guard lock(data_mutex_);
    SCHECK_FORMAT(
        last_flushed_change_metadata_op_id_ <= last_applied_change_metadata_op_id_, IllegalState,
        "Superblock flush marker $0 ahead of apply marker $1", last_flushed_change_metadata_op_id_,
        last_applied_change_metadata_op_id_);
    bool is_drty = last_flushed_change_metadata_op_id_ < last_applied_change_metadata_op_id_;
    if (only_if_dirty && !is_drty) {
      // Skipping flush as in-memory metadata is not dirty.
      return Status::OK();
    }
    ToSuperBlockUnlocked(&pb);
    last_applied_change_metadata_op_id = last_applied_change_metadata_op_id_;
    ResetMinUnflushedChangeMetadataOpIdUnlocked();
  }
  TEST_SYNC_POINT_CALLBACK("RaftGroupMetadata::Flush", this);
  RETURN_NOT_OK(SaveToDiskUnlocked(pb));
  {
    // Update last_flushed_change_metadata_op_id_ only after disk write is complete. This removes
    // the need to hold flush_lock_ for reading last_flushed_change_metadata_op_id_.
    std::lock_guard lock(data_mutex_);
    last_flushed_change_metadata_op_id_ = last_applied_change_metadata_op_id;
  }
  TRACE("Metadata flushed");
  VLOG_WITH_PREFIX(3) << "RaftGroupMetadata flushed";

  return Status::OK();
}

Status RaftGroupMetadata::SaveTo(const std::string& path) {
  RaftGroupReplicaSuperBlockPB pb;
  {
    std::lock_guard lock(data_mutex_);
    ToSuperBlockUnlocked(&pb);
  }
  LOG_WITH_FUNC(INFO) << "path: " << path << ", pb: " << AsString(pb);

  return SaveToDiskUnlocked(pb, path);
}

Status RaftGroupMetadata::ReplaceSuperBlock(const RaftGroupReplicaSuperBlockPB &pb) {
  {
    MutexLock l(flush_lock_);
    RETURN_NOT_OK_PREPEND(SaveToDiskUnlocked(pb), "Unable to replace superblock");
  }

  RETURN_NOT_OK_PREPEND(LoadFromSuperBlock(pb, /* local_superblock = */ false),
                        "Failed to load data from superblock protobuf");

  return Status::OK();
}

Result<std::string> RaftGroupMetadata::FilePath() const {
  return fs_manager_->GetRaftGroupMetadataPath(raft_group_id_);
}

Status RaftGroupMetadata::SaveToDiskUnlocked(
    const RaftGroupReplicaSuperBlockPB &pb, const std::string& path) {
  if (path.empty()) {
    flush_lock_.AssertAcquired();
    return SaveToDiskUnlocked(pb, VERIFY_RESULT(FilePath()));
  }

  SCOPED_WAIT_STATUS(SaveRaftGroupMetadataToDisk);
  RETURN_NOT_OK_PREPEND(pb_util::WritePBContainerToPath(
                            fs_manager_->encrypted_env(), path, pb,
                            pb_util::OVERWRITE, pb_util::SYNC),
                        Format("Failed to write Raft group metadata $0", raft_group_id_));

  return Status::OK();
}

Status RaftGroupMetadata::MergeWithRestored(
    const std::string& path, dockv::OverwriteSchemaPacking overwrite) {
  RaftGroupReplicaSuperBlockPB snapshot_superblock;
  RETURN_NOT_OK(ReadSuperBlockFromDisk(&snapshot_superblock, path));
  LOG_WITH_FUNC(INFO) << "Snapshot superblock: " << AsString(snapshot_superblock);
  std::lock_guard lock(data_mutex_);
  return kv_store_.MergeWithRestored(
      snapshot_superblock.kv_store(), primary_table_id_, colocated_, overwrite);
}

Status RaftGroupMetadata::ReadSuperBlockFromDisk(
    RaftGroupReplicaSuperBlockPB* superblock, const std::string& path) const {
  if (path.empty()) {
    return ReadSuperBlockFromDisk(superblock, VERIFY_RESULT(FilePath()));
  }

  return ReadSuperBlockFromDisk(fs_manager_->encrypted_env(), path, superblock);
}

Status RaftGroupMetadata::ReadSuperBlockFromDisk(
    Env* env, const std::string& path, RaftGroupReplicaSuperBlockPB* superblock) {
  RETURN_NOT_OK_PREPEND(
      pb_util::ReadPBContainerFromPath(env, path, superblock),
      Format("Could not load Raft group metadata from $0", path));
  return Status::OK();
}

void RaftGroupMetadata::ToSuperBlock(RaftGroupReplicaSuperBlockPB* superblock) const {
  // acquire the lock so that rowsets_ doesn't get changed until we're finished.
  std::lock_guard lock(data_mutex_);
  ToSuperBlockUnlocked(superblock);
}

void RaftGroupMetadata::ToSuperBlockUnlocked(RaftGroupReplicaSuperBlockPB* superblock) const {
  // Convert to protobuf.
  RaftGroupReplicaSuperBlockPB pb;
  pb.set_raft_group_id(raft_group_id_);
  partition_->ToPB(pb.mutable_partition());

  kv_store_.ToPB(primary_table_id_, pb.mutable_kv_store());

  pb.set_wal_dir(wal_dir_);
  pb.set_tablet_data_state(tablet_data_state_);
  if (!tombstone_last_logged_opid_.empty()) {
    tombstone_last_logged_opid_.ToPB(pb.mutable_tombstone_last_logged_opid());
  }

  pb.set_primary_table_id(primary_table_id_);
  pb.set_colocated(colocated_);
  pb.set_cdc_min_replicated_index(cdc_min_replicated_index_);
  cdc_sdk_min_checkpoint_op_id_.ToPB(pb.mutable_cdc_sdk_min_checkpoint_op_id());
  pb.set_cdc_sdk_safe_time(cdc_sdk_safe_time_.ToUint64());
  if (index_backfill_ordering_generation_.active ||
      index_backfill_ordering_generation_.released_marked_write_watermark != 0) {
    // A released record persists too: the watermark is the downgrade fence's proof that
    // all marked WAL entries sit below the flushed frontier.
    auto* generation_pb = pb.mutable_index_backfill_ordering_generation();
    generation_pb->set_active(index_backfill_ordering_generation_.active);
    generation_pb->set_table_id(index_backfill_ordering_generation_.table_id);
    generation_pb->set_base_op_index(index_backfill_ordering_generation_.base_op_index);
    generation_pb->set_retention_barrier_ht(
        index_backfill_ordering_generation_.retention_barrier_ht.ToUint64());
    generation_pb->set_backfill_read_ht(
        index_backfill_ordering_generation_.backfill_read_ht.ToUint64());
    generation_pb->set_write_id_floor_version(
        index_backfill_ordering_generation_.write_id_floor_version);
    generation_pb->set_released_marked_write_watermark(
        index_backfill_ordering_generation_.released_marked_write_watermark);
  }
  pb.set_is_under_xcluster_replication(is_under_xcluster_replication_);
  pb.set_hidden(hidden_);
  if (restoration_hybrid_time_) {
    pb.set_restoration_hybrid_time(restoration_hybrid_time_.ToUint64());
  }
  pb.set_is_under_cdc_sdk_replication(is_under_cdc_sdk_replication_);

  if (!split_op_id_.empty()) {
    split_op_id_.ToPB(pb.mutable_split_op_id());
    auto& split_child_table_ids = *pb.mutable_split_child_tablet_ids();
    split_child_table_ids.Reserve(narrow_cast<int>(split_child_tablet_ids_.size()));
    for (const auto& split_child_tablet_id : split_child_tablet_ids_) {
      *split_child_table_ids.Add() = split_child_tablet_id;
    }
  }

  pb.set_last_attempted_clone_seq_no(last_attempted_clone_seq_no_);

  if (!active_restorations_.empty()) {
    auto& active_restorations = *pb.mutable_active_restorations();
    active_restorations.Reserve(narrow_cast<int>(active_restorations_.size()));
    for (const auto& id : active_restorations_) {
      active_restorations.Add()->assign(id.AsSlice().cdata(), id.size());
    }
  }

  if (!hosted_services_.empty()) {
    auto& hosted_services = *pb.mutable_hosted_stateful_services();
    hosted_services.Reserve(narrow_cast<int>(hosted_services_.size()));
    for (const auto& service_kind : hosted_services_) {
      *hosted_services.Add() = service_kind;
    }
  }

  if (last_applied_change_metadata_op_id_.valid()) {
    last_applied_change_metadata_op_id_.ToPB(pb.mutable_last_flushed_change_metadata_op_id());
  }

  superblock->Swap(&pb);
}

void RaftGroupMetadata::SetSchema(const Schema& schema,
                                  const IndexMap& index_map,
                                  const std::vector<DeletedColumn>& deleted_cols,
                                  const SchemaVersion version,
                                  const OpId& op_id,
                                  const TableId& table_id,
                                  HybridTime hybrid_time) {
  std::lock_guard lock(data_mutex_);
  SetSchemaUnlocked(schema, index_map, deleted_cols, version, op_id, table_id, hybrid_time);
}

void RaftGroupMetadata::SetSchemaUnlocked(const Schema& schema,
                                  const IndexMap& index_map,
                                  const std::vector<DeletedColumn>& deleted_cols,
                                  const SchemaVersion version,
                                  const OpId& op_id,
                                  const TableId& table_id,
                                  HybridTime hybrid_time) {
  DCHECK(data_mutex_.is_locked());
  DCHECK(schema.has_column_ids());
  TableId target_table_id = table_id.empty() ? primary_table_id_ : table_id;
  auto it = kv_store_.tables.find(target_table_id);
  CHECK(it != kv_store_.tables.end());
  TableInfoPtr new_table_info = std::make_shared<TableInfo>(*it->second,
                                                            schema,
                                                            index_map,
                                                            deleted_cols,
                                                            version);
  new_table_info->EraseDeletedColumnsInSchema();
  if (target_table_id != primary_table_id_) {
    if (schema.table_properties().is_ysql_catalog_table()) {
      // TODO(alex): cotable_id should be copied from original schema, do we need this section?
      //             Might be related to #5017, #6107
      auto cotable_id = CHECK_RESULT(Uuid::FromHexString(target_table_id));
      new_table_info->doc_read_context->SetCotableId(cotable_id);
    }
    // Ensure colocation ID remains unchanged.
    const auto& old_schema = it->second->schema();
    CHECK(old_schema.has_colocation_id() == schema.has_colocation_id())
            << "Attempted to change colocation state for table " << table_id
            << " from " << old_schema.has_colocation_id()
            << " to " << schema.has_colocation_id();
    CHECK(!old_schema.has_colocation_id() ||
          old_schema.colocation_id() == schema.colocation_id())
            << "Attempted to change colocation ID for table " << table_id
            << " from " << old_schema.colocation_id()
            << " to " << schema.colocation_id();

    if (schema.has_colocation_id()) {
      auto colocation_it = kv_store_.colocation_to_table.find(schema.colocation_id());
      CHECK(colocation_it != kv_store_.colocation_to_table.end());
      colocation_it->second = new_table_info;
    }
  }
  // While under CDCSDK replication, record the outgoing schema version's boundary. WAL entries
  // below this op id can only be packed with that version or older ones, so OldSchemaGC must retain
  // their packings until the CDCSDK checkpoint passes it.
  if (is_under_cdc_sdk_replication_ && op_id.valid() && version > it->second->schema_version) {
    new_table_info->cdcsdk_schema_version_boundaries.emplace(it->second->schema_version, op_id);
  }
  VLOG_WITH_PREFIX(1) << raft_group_id_ << " Updating table " << target_table_id
                      << " to Schema version " << version
                      << " from \n" << AsString(it->second)
                      << " to \n" << AsString(new_table_info);
  auto old_index_map = it->second->index_map;
  it->second.swap(new_table_info);
  UpdateVectorIndexDeactivationUnlocked(*old_index_map, index_map, hybrid_time);
  // Update op id if it is a change metadata operation.
  // We don't update if the passed op id is invalid. Cases when this will happen:
  // 1. If we are replaying during tablet bootstrap and last_flushed_change_metadata_op_id
  // was invalid - For e.g. after upgrade when new code reads old data.
  // In such a case, we ensure that we are no worse than old code's behavior
  // which essentially implies that we mute this new logic until
  // we get a new change metadata operation request post tablet bootstrap.
  // 2. During remote bootstrap in RemoteBootstrapClient::Start.
  OnChangeMetadataOperationAppliedUnlocked(op_id);
}

void RaftGroupMetadata::UpdateVectorIndexDeactivationUnlocked(
    const IndexMap& old_index_map, const IndexMap& new_index_map, HybridTime hybrid_time) {
  // Removed by a DROP INDEX alter, or by a restore to before the index was created. A snapshot
  // schedule can keep the index on the tablet, but no restore needs its rows written after
  // hybrid_time: after a drop, a restore can bring it back only as of a time before the YSQL
  // commit, which precedes this operation, and after a restore to before its creation, bringing it
  // back would be a forward restore. Remote bootstrap passes no hybrid time and leaves the map as
  // is.
  if (hybrid_time.is_valid()) {
    for (const auto& [index_id, _] : old_index_map) {
      if (!new_index_map.contains(index_id)) {
        SetVectorIndexDeactivatedHtUnlocked(index_id, hybrid_time);
      }
    }
  }
  // Added back by a restore to before the drop. A newly created index has no cutoff to clear.
  for (const auto& [index_id, _] : new_index_map) {
    if (!old_index_map.contains(index_id)) {
      SetVectorIndexDeactivatedHtUnlocked(index_id, HybridTime());
    }
  }
}

void RaftGroupMetadata::SetVectorIndexDeactivatedHtUnlocked(
    const TableId& index_id, HybridTime hybrid_time) {
  auto it = kv_store_.tables.find(index_id);
  if (it == kv_store_.tables.end() || !it->second->IsVectorIndex() ||
      it->second->vector_index_deactivated_ht == hybrid_time) {
    return;
  }
  LOG_WITH_PREFIX(INFO)
      << "Vector index " << index_id << " deactivated hybrid time: "
      << it->second->vector_index_deactivated_ht << " -> " << hybrid_time;
  const auto& old_info = *it->second;
  auto new_info = std::make_shared<TableInfo>(
      old_info, old_info.schema(), *old_info.index_map, std::vector<DeletedColumn>(),
      old_info.schema_version);
  new_info->vector_index_deactivated_ht = hybrid_time;
  auto status = SetTableInfoUnlocked(it, new_info);
  LOG_IF_WITH_PREFIX(DFATAL, !status.ok())
      << "Failed to set deactivated hybrid time of vector index " << index_id << ": " << status;
}

void RaftGroupMetadata::InsertPackedSchemaForXClusterTarget(
    const Schema& schema, const qlexpr::IndexMap& index_map, const SchemaVersion version,
    const OpId& op_id, const TableId& table_id) {
  std::lock_guard lock(data_mutex_);
  TableId target_table_id = table_id.empty() ? primary_table_id_ : table_id;
  auto table_info_ptr = FindOrNull(kv_store_.tables, target_table_id);
  CHECK_NOTNULL(table_info_ptr);

  // First insert the packed schema with schema_version - 1.
  // Don't drop any columns as part of inserting the packed schema.
  auto dropped_cols = std::vector<DeletedColumn>();
  auto temp_table_info =
      std::make_shared<TableInfo>(**table_info_ptr, schema, index_map, dropped_cols, version - 1);

  // Then re-insert the original schema with the new schema_version.
  auto new_table_info = std::make_shared<TableInfo>(
      *temp_table_info, (*table_info_ptr)->schema(), index_map, dropped_cols, version);

  table_info_ptr->swap(new_table_info);

  // Also update the colocation map if needed.
  if (target_table_id != primary_table_id_ && schema.has_colocation_id()) {
    auto colocated_table = FindOrNull(kv_store_.colocation_to_table, schema.colocation_id());
    CHECK_NOTNULL(colocated_table);
    *colocated_table = *table_info_ptr;
  }

  OnChangeMetadataOperationAppliedUnlocked(op_id);
}

void RaftGroupMetadata::SetPartitionSchema(const dockv::PartitionSchema& partition_schema) {
  std::lock_guard lock(data_mutex_);
  auto& tables = kv_store_.tables;
  auto it = tables.find(primary_table_id_);
  CHECK(it != tables.end());
  it->second->partition_schema = partition_schema;
}

void RaftGroupMetadata::SetTableName(
    const string& namespace_name, const string& table_name,
    const OpId& op_id, const TableId& table_id) {
  std::lock_guard lock(data_mutex_);
  SetTableNameUnlocked(namespace_name, table_name, op_id, table_id);
}

void RaftGroupMetadata::SetTableNameUnlocked(
    const string& namespace_name, const string& table_name,
    const OpId& op_id, const TableId& table_id) {
  DCHECK(data_mutex_.is_locked());
  auto& tables = kv_store_.tables;
  auto& id = table_id.empty() ? primary_table_id_ : table_id;
  auto it = tables.find(id);
  CHECK(it != tables.end());
  it->second->namespace_name = namespace_name;
  it->second->table_name = table_name;
  OnChangeMetadataOperationAppliedUnlocked(op_id);
}

void RaftGroupMetadata::SetSchemaAndTableName(
    const Schema& schema, const IndexMap& index_map,
    const std::vector<DeletedColumn>& deleted_cols,
    const SchemaVersion version, const std::string& namespace_name,
    const std::string& table_name, const OpId& op_id, const TableId& table_id,
    HybridTime hybrid_time) {
  std::lock_guard lock(data_mutex_);
  SetSchemaUnlocked(schema, index_map, deleted_cols, version, op_id, table_id, hybrid_time);
  SetTableNameUnlocked(namespace_name, table_name, op_id, table_id);
}

Result<TableInfoPtr> RaftGroupMetadata::AddTable(
    const std::string& table_id, const std::string& namespace_name,
    const NamespaceId& namespace_id, const std::string& table_name,
    const TableType table_type, const Schema& schema, const IndexMap& index_map,
    const dockv::PartitionSchema& partition_schema, const std::optional<IndexInfo>& index_info,
    const SchemaVersion schema_version, const OpId& op_id, HybridTime ht,
    const TableId& pg_table_id, const SkipTableTombstoneCheck skip_table_tombstone_check,
    const google::protobuf::RepeatedPtrField<dockv::SchemaPackingPB>& old_schema_packings,
    bool vector_reverse_mapping_repair_pending) {
  DCHECK(schema.has_column_ids());
  std::lock_guard lock(data_mutex_);
  Primary primary(table_id == primary_table_id_);
  TableInfoPtr new_table_info = std::make_shared<TableInfo>(log_prefix_,
                                                            primary,
                                                            table_id,
                                                            namespace_name,
                                                            namespace_id,
                                                            table_name,
                                                            table_type,
                                                            schema,
                                                            index_map,
                                                            index_info,
                                                            schema_version,
                                                            partition_schema,
                                                            op_id,
                                                            ht,
                                                            pg_table_id,
                                                            skip_table_tombstone_check);
  if (!primary) {
    if (schema.table_properties().is_ysql_catalog_table()) {
      // TODO(alex): cotable_id seems to be properly copied from schema, do we need this section?
      //             Might be related to #5017, #6107
      new_table_info->doc_read_context->SetCotableId(new_table_info->cotable_id);
    }
  }
  if (!old_schema_packings.empty()) {
    RETURN_NOT_OK(new_table_info->doc_read_context->schema_packing_storage.InsertSchemas(
        old_schema_packings, /* could_be_present */ false, dockv::OverwriteSchemaPacking::kFalse));
  }

  new_table_info->vector_reverse_mapping_repair_pending = vector_reverse_mapping_repair_pending;

  auto& tables = kv_store_.tables;
  auto[iter, inserted] = tables.emplace(table_id, new_table_info);
  OnChangeMetadataOperationAppliedUnlocked(op_id);
  if (inserted) {
    VLOG_WITH_PREFIX(1) << "Added table with schema version " << schema_version << "\n"
                        << AsString(new_table_info);
    kv_store_.UpdateColocationMap(new_table_info);
    return new_table_info;
  }

  const auto& existing_table = *iter->second;
  VLOG_WITH_PREFIX(1) << "Updating to Schema version " << schema_version << " from\n"
                      << AsString(existing_table) << "\nto\n"
                      << AsString(new_table_info);

  if (!existing_table.schema().table_properties().is_ysql_catalog_table() &&
      schema.table_properties().is_ysql_catalog_table()) {
    // This must be the one-time migration with transactional DDL being turned on for the first
    // time on this cluster.
    return iter->second;
  }

  // We never expect colocation IDs to mismatch.
  const auto& existing_schema = existing_table.schema();
  SCHECK_EQ(existing_schema.has_colocation_id(), schema.has_colocation_id(), InvalidArgument,
            Format("Attempted to change colocation state for table $0", table_id));

  if (existing_schema.has_colocation_id()) {
    SCHECK_EQ(existing_schema.colocation_id(), schema.colocation_id(), InvalidArgument,
              Format("Attempted to change colocation ID for table $0", table_id));
  }

  if (schema.colocation_id() && !kv_store_.colocation_to_table.count(schema.colocation_id())) {
    return STATUS_FORMAT(
        IllegalState, "Missing entry in colocation table: $0, $1",
        schema.colocation_id(), kv_store_.colocation_to_table);
  }

  return iter->second;
}

void RaftGroupMetadata::RemoveTable(const TableId& table_id, const OpId& op_id) {
  std::lock_guard lock(data_mutex_);
  auto& tables = kv_store_.tables;
  auto it = tables.find(table_id);
  if (it != tables.end()) {
    auto colocation_id = it->second->schema().colocation_id();
    if (colocation_id) {
      VLOG(1) << it->second->LogPrefix()
              << Format("Removing from colocation map: $0 -> {$1}",
                        colocation_id, it->second);
      kv_store_.colocation_to_table.erase(colocation_id);
    }
    tables.erase(it);
  }
  OnChangeMetadataOperationAppliedUnlocked(op_id);
}

string RaftGroupMetadata::data_root_dir() const {
  const auto& rocksdb_dir = kv_store_.rocksdb_dir;
  if (rocksdb_dir.empty()) {
    return "";
  } else {
    auto data_root_dir = DirName(DirName(rocksdb_dir));
    if (strcmp(BaseName(data_root_dir).c_str(), FsManager::kRocksDBDirName) == 0) {
      data_root_dir = DirName(data_root_dir);
    }
    return data_root_dir;
  }
}

string RaftGroupMetadata::wal_root_dir() const {
  std::string wal_dir = this->wal_dir();

  if (wal_dir.empty()) {
    return "";
  }

  auto wal_root_dir = DirName(wal_dir);
  if (strcmp(BaseName(wal_root_dir).c_str(), FsManager::kWalDirName) != 0) {
    wal_root_dir = DirName(wal_root_dir);
  }
  return wal_root_dir;
}

Status RaftGroupMetadata::set_namespace_id(const NamespaceId& namespace_id) {
  {
    std::lock_guard lock(data_mutex_);
    primary_table_info_unlocked()->namespace_id = namespace_id;
  }
  return Flush();
}

void RaftGroupMetadata::set_wal_retention_secs(uint32 wal_retention_secs) {
  std::lock_guard lock(data_mutex_);
  auto it = kv_store_.tables.find(primary_table_id_);
  if (it == kv_store_.tables.end()) {
    LOG_WITH_PREFIX(DFATAL) << "Unable to set WAL retention time for primary table "
                            << primary_table_id_;
    return;
  }
  it->second->wal_retention_secs = wal_retention_secs;
  LOG_WITH_PREFIX(INFO) << "Set RaftGroupMetadata wal retention time to "
                        << wal_retention_secs << " seconds";
}

uint32_t RaftGroupMetadata::wal_retention_secs() const {
  std::lock_guard lock(data_mutex_);
  auto it = kv_store_.tables.find(primary_table_id_);
  if (it == kv_store_.tables.end()) {
    return 0;
  }
  return it->second->wal_retention_secs;
}

Status RaftGroupMetadata::set_cdc_min_replicated_index(int64 cdc_min_replicated_index) {
  {
    std::lock_guard lock(data_mutex_);
    if (cdc_min_replicated_index_ == cdc_min_replicated_index) {
      return Status::OK();
    }
    cdc_min_replicated_index_ = cdc_min_replicated_index;
  }
  return Flush();
}

int64_t RaftGroupMetadata::cdc_min_replicated_index() const {
  std::lock_guard lock(data_mutex_);
  return cdc_min_replicated_index_;
}

OpId RaftGroupMetadata::cdc_sdk_min_checkpoint_op_id() const {
  std::lock_guard lock(data_mutex_);
  return cdc_sdk_min_checkpoint_op_id_;
}

HybridTime RaftGroupMetadata::cdc_sdk_safe_time() const {
  std::lock_guard lock(data_mutex_);
  return cdc_sdk_safe_time_;
}

bool RaftGroupMetadata::is_under_cdc_sdk_replication() const {
  std::lock_guard lock(data_mutex_);
  return is_under_cdc_sdk_replication_;
}

Status RaftGroupMetadata::set_cdc_sdk_min_checkpoint_op_id(const OpId& cdc_min_checkpoint_op_id) {
  {
    std::lock_guard lock(data_mutex_);
    if (!SetCdcSdkMinCheckpointOpIdUnlocked(cdc_min_checkpoint_op_id)) {
      return Status::OK();
    }
  }
  return Flush();
}

namespace {

// Whether an active CDC stream exists given its min checkpoint; an op id that is neither valid
// nor the "no stream" markers keeps the existing value.
bool IsUnderCdcSdkReplication(const OpId& cdc_min_checkpoint_op_id, bool existing_value) {
  if (cdc_min_checkpoint_op_id == OpId::Max() || cdc_min_checkpoint_op_id == OpId::Invalid()) {
    return false;
  } else if (cdc_min_checkpoint_op_id.valid()) {
    // Any OpId less than OpId::Max() indicates we are actively streaming from this tablet.
    return true;
  } else {
    return existing_value;
  }
}

} // namespace

bool RaftGroupMetadata::SetCdcSdkMinCheckpointOpIdUnlocked(const OpId& cdc_min_checkpoint_op_id) {
  const bool is_under_cdc_sdk_replication =
      IsUnderCdcSdkReplication(cdc_min_checkpoint_op_id, is_under_cdc_sdk_replication_);
  if (cdc_sdk_min_checkpoint_op_id_ == cdc_min_checkpoint_op_id &&
      is_under_cdc_sdk_replication_ == is_under_cdc_sdk_replication) {
    return false;
  }
  cdc_sdk_min_checkpoint_op_id_ = cdc_min_checkpoint_op_id;
  is_under_cdc_sdk_replication_ = is_under_cdc_sdk_replication;
  return true;
}

Status RaftGroupMetadata::set_cdc_sdk_safe_time(const HybridTime& cdc_sdk_safe_time) {
  {
    std::lock_guard lock(data_mutex_);
    if (cdc_sdk_safe_time_ == cdc_sdk_safe_time) {
      return Status::OK();
    }
    cdc_sdk_safe_time_ = cdc_sdk_safe_time;
  }
  return Flush();
}

Status RaftGroupMetadata::set_index_backfill_ordering_generation(
    const IndexBackfillOrderingGeneration& generation) {
  // The durable form of an inactive generation is field absence -- except for the release
  // watermark, which by design outlives the generation (the downgrade fence reads it until
  // the flushed frontier passes it). Normalize inactive records to watermark-only so the
  // in-memory and durable states stay identical; the contract for callers is "set an active
  // generation, or a watermark-only (possibly empty) release record".
  IndexBackfillOrderingGeneration normalized;
  if (generation.active) {
    normalized = generation;
  } else {
    normalized.released_marked_write_watermark = generation.released_marked_write_watermark;
  }
  DCHECK(generation == normalized)
      << "Inactive ordering generation with populated fields: " << generation;
  {
    std::lock_guard lock(data_mutex_);
    index_backfill_ordering_generation_ = normalized;
    NotifyIndexBackfillOrderingGenerationListenerUnlocked();
  }
  return Flush();
}

IndexBackfillOrderingGeneration RaftGroupMetadata::index_backfill_ordering_generation() const {
  std::lock_guard lock(data_mutex_);
  return index_backfill_ordering_generation_;
}

bool RaftGroupMetadata::RaiseReleasedMarkedWriteWatermark(int64_t op_index) {
  std::lock_guard lock(data_mutex_);
  auto& generation = index_backfill_ordering_generation_;
  if (generation.active || generation.released_marked_write_watermark >= op_index) {
    return false;
  }
  generation.released_marked_write_watermark = op_index;
  NotifyIndexBackfillOrderingGenerationListenerUnlocked();
  return true;
}

void RaftGroupMetadata::SetIndexBackfillOrderingGenerationListener(
    IndexBackfillOrderingGenerationListener listener) {
  std::lock_guard lock(data_mutex_);
  index_backfill_ordering_generation_listener_ = std::move(listener);
  // Seeding under the same lock as every mutation is what makes installation window-free.
  NotifyIndexBackfillOrderingGenerationListenerUnlocked();
}

void RaftGroupMetadata::WithIndexBackfillOrderingGeneration(
    const std::function<void(const IndexBackfillOrderingGeneration&)>& fn) const {
  std::lock_guard lock(data_mutex_);
  fn(index_backfill_ordering_generation_);
}

void RaftGroupMetadata::NotifyIndexBackfillOrderingGenerationListenerUnlocked() {
  if (index_backfill_ordering_generation_listener_) {
    index_backfill_ordering_generation_listener_(
        raft_group_id_, index_backfill_ordering_generation_);
  }
}

Status RaftGroupMetadata::set_all_cdc_retention_barriers(
    int64 cdc_min_replicated_index,
    bool set_cdc_min_replicated_index_check,
    const OpId& cdc_min_checkpoint_op_id,
    bool set_cdc_min_checkpoint_op_id_check,
    const HybridTime& cdc_sdk_safe_time,
    bool set_cdc_sdk_safe_time_check) {
  bool changed = false;
  {
    std::lock_guard lock(data_mutex_);
    if (set_cdc_min_replicated_index_check &&
        cdc_min_replicated_index_ != cdc_min_replicated_index) {
      cdc_min_replicated_index_ = cdc_min_replicated_index;
      changed = true;
    }

    if (set_cdc_min_checkpoint_op_id_check) {
      changed = SetCdcSdkMinCheckpointOpIdUnlocked(cdc_min_checkpoint_op_id) || changed;
    }

    if (set_cdc_sdk_safe_time_check && cdc_sdk_safe_time_ != cdc_sdk_safe_time) {
      cdc_sdk_safe_time_ = cdc_sdk_safe_time;
      changed = true;
    }
  }
  return changed ? Flush() : Status::OK();
}

Status RaftGroupMetadata::SetAllCDCRetentionBarriers(
    int64 cdc_wal_index, OpId cdc_sdk_intents_op_id, HybridTime cdc_sdk_history_cutoff,
    bool require_history_cutoff, bool initial_retention_barrier,
    CDCRetentionBarrierMoveSelector barrier_move_selector) {

  bool set_cdc_min_replicated_index_check = false;
  bool set_cdc_min_checkpoint_op_id_check = false;
  bool set_cdc_sdk_safe_time_check = false;
  // WAL retention
  //  cdc_min_replicated_index : indicates if a WAL segment is being used by CDC
  //                             and thus impacts GC of the WAL segments
  if (barrier_move_selector.move_cdc_min_replicated_index &&
      (!initial_retention_barrier || cdc_min_replicated_index() > cdc_wal_index)) {
    VLOG_WITH_PREFIX(1) << "Setting cdc_min_replicated index WAL retention barrier to "
                        << cdc_wal_index;
    set_cdc_min_replicated_index_check = true;
  } else {
    VLOG_WITH_PREFIX(1) << "Skipping setting cdc_min_replicated index WAL retention barrier. "
                        << "Stricter requirement at " << cdc_min_replicated_index()
                        << ", current requirement is for " << cdc_wal_index;
  }

  // History Retention
  if (require_history_cutoff && barrier_move_selector.move_cdc_sdk_safe_time) {
    if (!initial_retention_barrier ||
        cdc_sdk_safe_time() == HybridTime::kInvalid ||
        cdc_sdk_safe_time() > cdc_sdk_history_cutoff) {
      VLOG_WITH_PREFIX(1) << "Setting history retention barrier to " << cdc_sdk_history_cutoff;
      set_cdc_sdk_safe_time_check = true;
    } else {
      VLOG_WITH_PREFIX(1) << "Skipping setting history retention barrier. "
                          << "Stricter requirement at " << cdc_sdk_safe_time()
                          << ", current requirement is for " << cdc_sdk_history_cutoff;
    }
  }

  // Intents Retention
  //  set_cdc_sdk_min_checkpoint_op_id - opid beyond which GC will not happen
  if (barrier_move_selector.move_cdc_sdk_min_checkpoint_op_id &&
      (!initial_retention_barrier ||
       cdc_sdk_min_checkpoint_op_id() == OpId::Invalid() ||
       cdc_sdk_min_checkpoint_op_id() > cdc_sdk_intents_op_id)) {
    VLOG_WITH_PREFIX(1) << "Setting intents retention barrier to " << cdc_sdk_intents_op_id;
    set_cdc_min_checkpoint_op_id_check = true;
  } else {
    VLOG_WITH_PREFIX(1) << "Skipping setting intents retention barrier. "
                        << "Stricter requirement at " << cdc_sdk_min_checkpoint_op_id()
                        << ", current requirement is for " << cdc_sdk_intents_op_id;
  }

  if (set_cdc_min_replicated_index_check ||
     set_cdc_min_checkpoint_op_id_check ||
     set_cdc_sdk_safe_time_check) {
    RETURN_NOT_OK(set_all_cdc_retention_barriers(cdc_wal_index,
                                                set_cdc_min_replicated_index_check,
                                                cdc_sdk_intents_op_id,
                                                set_cdc_min_checkpoint_op_id_check,
                                                cdc_sdk_history_cutoff,
                                                set_cdc_sdk_safe_time_check));
  }

  return Status::OK();
}

std::string RaftGroupMetadata::AllCDCRetentionBarriersToString() const {
  std::lock_guard lock(data_mutex_);

  std::ostringstream oss;
  oss << LogPrefix() << " CDC Retention Barriers: "
      << "cdc_min_replicated_index: " << cdc_min_replicated_index_
      << ", cdc_sdk_min_checkpoint_op_id: " << cdc_sdk_min_checkpoint_op_id_
      << ", cdc_sdk_safe_time: " << cdc_sdk_safe_time_;

  return oss.str();
}

Status RaftGroupMetadata::SetIsUnderXClusterReplicationAndFlush(
    bool is_under_xcluster_replication) {
  {
    std::lock_guard lock(data_mutex_);
    is_under_xcluster_replication_ = is_under_xcluster_replication;
  }
  return Flush();
}

bool RaftGroupMetadata::IsUnderXClusterReplication() const {
  std::lock_guard lock(data_mutex_);
  return is_under_xcluster_replication_;
}

void RaftGroupMetadata::SetHidden(bool value) {
  std::lock_guard lock(data_mutex_);
  hidden_ = value;
}

bool RaftGroupMetadata::hidden() const {
  std::lock_guard lock(data_mutex_);
  return hidden_;
}

void RaftGroupMetadata::SetRestorationHybridTime(HybridTime value) {
  std::lock_guard lock(data_mutex_);
  restoration_hybrid_time_ = std::max(restoration_hybrid_time_, value);
}

HybridTime RaftGroupMetadata::restoration_hybrid_time() const {
  std::lock_guard lock(data_mutex_);
  return restoration_hybrid_time_;
}

void RaftGroupMetadata::set_tablet_data_state(TabletDataState state) {
  std::lock_guard lock(data_mutex_);
  tablet_data_state_ = state;
}

const std::string& RaftGroupMetadata::LogPrefix() const {
  return log_prefix_;
}

OpId RaftGroupMetadata::tombstone_last_logged_opid() const {
  std::lock_guard lock(data_mutex_);
  return tombstone_last_logged_opid_;
}

bool RaftGroupMetadata::IsSysCatalog() const {
  std::lock_guard lock(data_mutex_);
  return primary_table_id_ == master::kSysCatalogTableId;
}

bool RaftGroupMetadata::colocated() const {
  std::lock_guard lock(data_mutex_);
  return colocated_;
}

// Returns whether lazy superblock flush is enabled for the tablet. It requires
// lazily_flush_superblock flag to be true and the tablet to be colocated (currently this feature is
// only applicable on colocated table creation). This feature depends on
// last_flushed_change_metadata_op_id to be valid. Hence, additionally requires
// FLAGS_TEST_invalidate_last_change_metadata_op to be false.
//
// FLAGS_TEST_force_lazy_superblock_flush short-circuits everything to true so unit tests built on
// the non-colocated TabletTestHarness can still exercise this branch. See the flag's definition
// for the rationale and the TODO to replace it with a proper colocated test fixture.
LazySuperblockFlushEnabled RaftGroupMetadata::IsLazySuperblockFlushEnabled() const {
  if (PREDICT_FALSE(FLAGS_TEST_force_lazy_superblock_flush)) {
    return LazySuperblockFlushEnabled::kTrue;
  }
  bool lazy_superblock_flush_enabled = !FLAGS_TEST_invalidate_last_change_metadata_op &&
                                       FLAGS_lazily_flush_superblock && colocated() &&
                                       !IsSysCatalog();
  return LazySuperblockFlushEnabled(lazy_superblock_flush_enabled);
}

TabletDataState RaftGroupMetadata::tablet_data_state() const {
  std::lock_guard lock(data_mutex_);
  return tablet_data_state_;
}

std::vector<TabletId> RaftGroupMetadata::split_child_tablet_ids() const {
  std::lock_guard lock(data_mutex_);
  return split_child_tablet_ids_;
}

OpId RaftGroupMetadata::split_op_id() const {
  std::lock_guard lock(data_mutex_);
  return split_op_id_;
}

uint64_t RaftGroupMetadata::split_generation() const {
  std::lock_guard lock(data_mutex_);
  return kv_store_.split_generation;
}

void RaftGroupMetadata::set_split_generation(uint64_t value) {
  std::lock_guard lock(data_mutex_);
  kv_store_.split_generation = value;
}

OpId RaftGroupMetadata::GetOpIdToDeleteAfterAllApplied() const {
  std::lock_guard lock(data_mutex_);
  if (tablet_data_state_ != TabletDataState::TABLET_DATA_SPLIT_COMPLETED || hidden_) {
    return OpId::Invalid();
  }
  return split_op_id_;
}

void RaftGroupMetadata::SetSplitDone(
    const OpId& op_id, const std::vector<TabletId>& children) {
  std::lock_guard lock(data_mutex_);
  tablet_data_state_ = TabletDataState::TABLET_DATA_SPLIT_COMPLETED;
  split_op_id_ = op_id;
  split_child_tablet_ids_ = children;
}

void RaftGroupMetadata::MarkClonesAttemptedUpTo(uint32_t clone_request_seq_no) {
  std::lock_guard lock(data_mutex_);
  DCHECK(last_attempted_clone_seq_no_ < clone_request_seq_no);
  last_attempted_clone_seq_no_ = clone_request_seq_no;
}

bool RaftGroupMetadata::HasAttemptedClone(uint32_t clone_request_seq_no) {
  std::lock_guard lock(data_mutex_);
  return last_attempted_clone_seq_no_ >= clone_request_seq_no;
}

uint32_t RaftGroupMetadata::LastAttemptedCloneSeqNo() {
  std::lock_guard lock(data_mutex_);
  return last_attempted_clone_seq_no_;
}

bool RaftGroupMetadata::has_active_restoration() const {
  std::lock_guard lock(data_mutex_);
  return !active_restorations_.empty();
}

void RaftGroupMetadata::RegisterRestoration(const TxnSnapshotRestorationId& restoration_id) {
  std::lock_guard lock(data_mutex_);
  if (tablet_data_state_ == TabletDataState::TABLET_DATA_SPLIT_COMPLETED) {
    tablet_data_state_ = TabletDataState::TABLET_DATA_READY;
    split_op_id_ = OpId();
    split_child_tablet_ids_.clear();
  }
  if (std::find(active_restorations_.begin(), active_restorations_.end(), restoration_id) !=
      active_restorations_.end()) {
    return;
  }
  active_restorations_.push_back(restoration_id);
}

void RaftGroupMetadata::UnregisterRestoration(const TxnSnapshotRestorationId& restoration_id) {
  std::lock_guard lock(data_mutex_);
  Erase(restoration_id, &active_restorations_);
}

HybridTime RaftGroupMetadata::CheckCompleteRestorations(
    const RestorationCompleteTimeMap& restoration_complete_time) {
  std::lock_guard lock(data_mutex_);
  auto result = HybridTime::kMin;
  for (const auto& restoration_id : active_restorations_) {
    auto it = restoration_complete_time.find(restoration_id);
    if (it != restoration_complete_time.end() && it->second) {
      result = std::max(result, it->second);
    }
  }
  return result;
}

bool RaftGroupMetadata::CleanupRestorations(
    const RestorationCompleteTimeMap& restoration_complete_time) {
  bool result = false;
  std::lock_guard lock(data_mutex_);
  for (auto it = active_restorations_.begin(); it != active_restorations_.end();) {
    auto known_restoration_it = restoration_complete_time.find(*it);
    if (known_restoration_it == restoration_complete_time.end() || known_restoration_it->second) {
      it = active_restorations_.erase(it);
      result = true;
    } else {
      ++it;
    }
  }
  return result;
}

std::unordered_set<StatefulServiceKind> RaftGroupMetadata::GetHostedServiceList() const {
  std::lock_guard lock(data_mutex_);
  return hosted_services_;
}

void RaftGroupMetadata::DisableSchemaGC() {
  std::lock_guard lock(data_mutex_);
  ++disable_schema_gc_counter_;
}

void RaftGroupMetadata::EnableSchemaGC() {
  std::lock_guard lock(data_mutex_);
  --disable_schema_gc_counter_;
  LOG_IF(DFATAL, disable_schema_gc_counter_ < 0)
      << "Disable GC counter underflow: " << disable_schema_gc_counter_;
}

SchemaVersion RaftGroupMetadata::MinCDCSDKSchemaVersionToRetainUnlocked(
    const TableInfo& table_info) const {
  // No active CDCSDK stream on the tablet: no constraint.
  if (!is_under_cdc_sdk_replication_ || !cdc_sdk_min_checkpoint_op_id_.valid() ||
      cdc_sdk_min_checkpoint_op_id_ == OpId::Max()) {
    return std::numeric_limits<SchemaVersion>::max();
  }
  // Any WAL entry CDCSDK may still stream is at an index >= this bound. WAL entries are immutable
  // and invisible to the RocksDB frontiers which OldSchemaGC relies on, so the packings of the
  // versions they were packed with must be retained explicitly. Keep every version that was still
  // current at some op id >= the bound, i.e. whose boundary op id is above it.
  const auto bound = std::min(cdc_sdk_min_checkpoint_op_id_.index, cdc_min_replicated_index_);
  auto min_version = table_info.schema_version;
  for (auto it = table_info.cdcsdk_schema_version_boundaries.rbegin();
       it != table_info.cdcsdk_schema_version_boundaries.rend() && it->second.index > bound; ++it) {
    min_version = it->first;
  }
  return min_version;
}

Status RaftGroupMetadata::OldSchemaGC(
    const docdb::CotableSchemaVersionMap& versions) {
  bool need_flush = false;
  {
    std::lock_guard lock(data_mutex_);
    if (disable_schema_gc_counter_ != 0) {
      // Could skip schema GC at all, because it will be cleaned after next compaction.
      return Status::OK();
    }
    for (const auto& [table_id, schema_version] : versions) {
      auto it = table_id.IsNil() ? kv_store_.tables.find(primary_table_id_)
                                 : kv_store_.tables.find(table_id.ToHexString());
      if (it == kv_store_.tables.end()) {
        YB_LOG_EVERY_N_SECS(WARNING, 1)
            << "Unknown table during " << __func__ << ": " << table_id.ToString();
        continue;
      }
      const auto& schema_packing_storage = it->second->doc_read_context->schema_packing_storage;
      const auto min_active = schema_packing_storage.registry().MinActiveVersion();
      auto new_min_schema_version = min_active.has_value() && min_active.value() < schema_version
                                        ? min_active.value()
                                        : schema_version;
      new_min_schema_version =
          std::min(new_min_schema_version, MinCDCSDKSchemaVersionToRetainUnlocked(*it->second));
      if (!schema_packing_storage.HasVersionBelow(new_min_schema_version)) {
        continue;
      }
      auto new_value = std::make_shared<TableInfo>(*it->second, new_min_schema_version);
      RETURN_NOT_OK(SetTableInfoUnlocked(it, std::move(new_value)));
      VLOG_WITH_PREFIX(1)
          << Format("After old schema GC, latest schema version of table $0($1) is $2",
                    it->second->table_name, it->second->table_id, it->second->schema_version)
          << ", new_value address: " << it->second.get();
      need_flush = true;
    }
  }

  if (!need_flush) {
    return Status::OK();
  }
  return Flush();
}

Result<docdb::CompactionSchemaInfo> RaftGroupMetadata::CotablePacking(
    const Uuid& cotable_id, uint32_t schema_version, HybridTime history_cutoff) {
  if (cotable_id.IsNil()) {
    return TableInfo::Packing(primary_table_info(), schema_version, history_cutoff);
  }

  auto res = GetTableInfo(cotable_id.ToHexString());
  if (!res.ok()) {
    return STATUS_FORMAT(
        NotFound, "Cannot find table info for: $0, raft group id: $1",
        cotable_id, raft_group_id_);
  }
  LOG_IF_WITH_PREFIX(FATAL, cotable_id != (*res)->cotable_id) << "Cotable id mismatch: "
      << cotable_id.ToHexString() << " vs " << (*res)->cotable_id.ToHexString();
  return TableInfo::Packing(*res, schema_version, history_cutoff);
}

Result<docdb::CompactionSchemaInfo> RaftGroupMetadata::ColocationPacking(
    ColocationId colocation_id, uint32_t schema_version, HybridTime history_cutoff) {
  TableInfoPtr table_info;
  {
    std::lock_guard lock(data_mutex_);
    auto it = kv_store_.colocation_to_table.find(colocation_id);
    if (it == kv_store_.colocation_to_table.end()) {
      return STATUS_FORMAT(
          NotFound, "Cannot find table info for colocation: $0, raft group id: $1",
          colocation_id, raft_group_id_);
    }
    table_info = it->second;
  }
  LOG_IF_WITH_PREFIX(FATAL, colocation_id != table_info->schema().colocation_id())
      << "Colocation id mismatch: " << colocation_id << " vs "
      << table_info->schema().colocation_id();
  return TableInfo::Packing(table_info, schema_version, history_cutoff);
}

Status RaftGroupMetadata::CheckCotablePacking(
    const Uuid& cotable_id, uint32_t schema_version, HybridTime history_cutoff) {
  if (!FLAGS_enable_schema_version_check) {
    return Status::OK();
  }
  const auto packing = CotablePacking(cotable_id, schema_version, history_cutoff);
  if (packing.ok() || packing.status().IsNotFound()) {
    return Status::OK();
  }
  return packing.status();
}

Status RaftGroupMetadata::CheckColocationPacking(
    ColocationId colocation_id, uint32_t schema_version, HybridTime history_cutoff) {
  if (!FLAGS_enable_schema_version_check) {
    return Status::OK();
  }
  const auto packing = ColocationPacking(colocation_id, schema_version, history_cutoff);
  if (packing.ok() || packing.status().IsNotFound()) {
    return Status::OK();
  }
  return packing.status();
}

// Apply path: table tombstone written for this colocation id, invalidate its tombstone-time cache.
// Invalidates under data_mutex_, which the TableInfo rebuilds that carry the cache state (schema
// GC, backfill done) also hold, so a notify lands either on the old context before the copy or on
// the new one.
void RaftGroupMetadata::NotifyTableTombstoneWritten(
    ColocationId colocation_id, HybridTime write_ht) {
  std::lock_guard lock(data_mutex_);
  auto table_info = GetTableInfoUnlocked(colocation_id);
  if (!table_info.ok()) {
    // Table may have been dropped; nothing to invalidate.
    return;
  }
  if ((*table_info)->doc_read_context) {
    (*table_info)->doc_read_context->OnTableTombstoneWritten(write_ht);
  }
}

// Cotable-id overload of the apply-path cache invalidate. Does nothing today: reads consult the
// cache only when the schema has a colocation_id, and only those contexts are armed. Kept so this
// is not missed if cotable-keyed tables (sys catalog, YCQL) ever use the cache.
void RaftGroupMetadata::NotifyTableTombstoneWritten(const Uuid& cotable_id, HybridTime write_ht) {
  if (cotable_id.IsNil()) {
    return;
  }
  std::lock_guard lock(data_mutex_);
  auto table_info = GetTableInfoUnlocked(cotable_id.ToHexString());
  if (!table_info.ok()) {
    return;
  }
  if ((*table_info)->doc_read_context) {
    (*table_info)->doc_read_context->OnTableTombstoneWritten(write_ht);
  }
}

// Turn on colocated tombstone-time caches at serve-ready SafeTime (watermark was kMax / off).
// Walks every colocated TableInfo on this tablet, so an ALTER of one table also re-arms (and
// bumps generation on) the others - a known cost in multi-table colocated databases.
//
// Fresh contexts start unarmed; skipping this only disables the cache (fail-closed). That claim
// does not cover RestoreCheckpoint, which can swap the regular DB under an already-armed context
// that still holds a warm value: there the gap is a content change with no invalidation (tracked
// follow-up), not a missing arm.
void RaftGroupMetadata::ArmColocatedTombstoneCaches(HybridTime safe_time) {
  // kMin.is_valid() is true and would make every read eligible; require a real HT so unarmed
  // stays fail-closed by construction (last_replicated_ defaults to kMin on an empty tablet).
  if (!safe_time.is_valid() || safe_time == HybridTime::kMax ||
      safe_time < HybridTime::kInitial) {
    return;
  }
  // Under data_mutex_ so a concurrent schema GC cannot copy a context's cache state before this
  // arms it and leave the replacement unarmed.
  std::lock_guard lock(data_mutex_);
  for (const auto& [_, table_info] : kv_store_.colocation_to_table) {
    if (table_info->doc_read_context && table_info->schema().has_colocation_id()) {
      table_info->doc_read_context->AdvanceTombstoneCacheWatermark(safe_time);
    }
  }
}

std::string RaftGroupMetadata::GetSubRaftGroupWalDir(const RaftGroupId& raft_group_id) const {
  std::lock_guard lock(data_mutex_);
  return JoinPathSegments(DirName(wal_dir_), MakeTabletDirName(raft_group_id));
}

std::string RaftGroupMetadata::GetSubRaftGroupDataDir(const RaftGroupId& raft_group_id) const {
  return JoinPathSegments(DirName(kv_store_.rocksdb_dir), MakeTabletDirName(raft_group_id));
}

// We directly init fields of a new metadata, so have to use NO_THREAD_SAFETY_ANALYSIS here.
Result<RaftGroupMetadataPtr> RaftGroupMetadata::CreateSplitChildMetadata(
    const RaftGroupId& raft_group_id, const Partition& partition,
    const std::string& lower_bound_key, const std::string& upper_bound_key)
    const NO_THREAD_SAFETY_ANALYSIS {
  RaftGroupReplicaSuperBlockPB superblock;
  ToSuperBlock(&superblock);

  superblock.set_raft_group_id(raft_group_id);
  superblock.set_wal_dir(GetSubRaftGroupWalDir(raft_group_id));
  superblock.set_tablet_data_state(TABLET_DATA_INIT_STARTED);
  superblock.clear_split_op_id();

  auto& kv_store = *superblock.mutable_kv_store();
  kv_store.set_kv_store_id(KvStoreId(raft_group_id).ToString());
  kv_store.set_lower_bound_key(lower_bound_key);
  kv_store.set_upper_bound_key(upper_bound_key);
  const std::string child_rocksdb_dir = GetSubRaftGroupDataDir(raft_group_id);
  kv_store.set_rocksdb_dir(child_rocksdb_dir);
  kv_store.set_rocksdb_parent_data_compacted(false);
  kv_store.set_split_generation(kv_store_.split_generation + 1);
  kv_store.set_last_full_compaction_time(kNoLastFullCompactionTime);
  kv_store.clear_post_split_compaction_file_number_upper_bound();

  // Rebuild tier_paths for the child tablet. ToSuperBlock() above copied the parent's paths, but
  // the child lives in its own rocksdb_dir, so each slot needs its own directory derived from the
  // same data root as the parent slot. BuildTierPaths derives all slots from the child's home dir.
  // With tiered storage disabled the child gets no tier_paths unless the parent already spans
  // several disks (written while the feature was on); then the slots are rebuilt so the child can
  // still reach SST files on non-home disks.
  const bool rebuild_tier_paths = FLAGS_enable_tiered_storage || kv_store.tier_paths_size() > 1;
  kv_store.clear_tier_paths();
  if (rebuild_tier_paths) {
    for (const auto& tp : BuildTierPaths(fs_manager_, child_rocksdb_dir)) {
      auto* tppb = kv_store.add_tier_paths();
      tppb->set_path_id(tp.path_id);
      tppb->set_tier(tp.tier);
      tppb->set_path(tp.path);
    }
  }

  partition.ToPB(superblock.mutable_partition());

  fs_manager_->SetTabletPathByDataPath(raft_group_id,
                                       GetDataRootFromTabletDir(kv_store_.rocksdb_dir));
  RaftGroupMetadataPtr metadata(new RaftGroupMetadata(fs_manager_, raft_group_id));
  RETURN_NOT_OK(metadata->LoadFromSuperBlock(superblock, /* local_superblock = */ true));
  metadata->state_ = kInitialized;
  RETURN_NOT_OK(metadata->Flush());
  return metadata;
}

Result<std::string> RaftGroupMetadata::TopSnapshotsDir() const {
  auto result = snapshots_dir();
  RETURN_NOT_OK_PREPEND(
      fs_manager()->CreateDirIfMissingAndSync(result),
      Format("Unable to create snapshots directory $0", result));
  return result;
}

Status MigrateSuperblock(RaftGroupReplicaSuperBlockPB* superblock) {
  return Status::OK();
}

std::shared_ptr<std::vector<DeletedColumn>> RaftGroupMetadata::deleted_cols(
    const TableId& table_id) const {
  DCHECK_NE(state_, kNotLoadedYet);
  const TableInfoPtr table_info =
      table_id.empty() ? primary_table_info() : CHECK_RESULT(GetTableInfo(table_id));
  return std::shared_ptr<std::vector<DeletedColumn>>(table_info, &table_info->deleted_cols);
}

std::string RaftGroupMetadata::namespace_name(const TableId& table_id) const {
  DCHECK_NE(state_, kNotLoadedYet);
  if (table_id.empty()) {
    return primary_table_info()->namespace_name;
  }
  const auto& table_info = CHECK_RESULT(GetTableInfo(table_id));
  return table_info->namespace_name;
}

NamespaceId RaftGroupMetadata::namespace_id() const {
  DCHECK_NE(state_, kNotLoadedYet);
  return primary_table_info()->namespace_id;
}

std::string RaftGroupMetadata::table_name(const TableId& table_id) const {
  DCHECK_NE(state_, kNotLoadedYet);
  return CHECK_RESULT(GetTableInfo(table_id))->table_name;
}

TableType RaftGroupMetadata::table_type(const TableId& table_id) const {
  DCHECK_NE(state_, kNotLoadedYet);
  if (table_id.empty()) {
    return primary_table_info()->table_type;
  }
  const auto& table_info = CHECK_RESULT(GetTableInfo(table_id));
  return table_info->table_type;
}

SchemaPtr RaftGroupMetadata::schema(const TableId& table_id) const {
  DCHECK_NE(state_, kNotLoadedYet);
  const TableInfoPtr table_info = CHECK_RESULT(GetTableInfo(table_id));
  return table_info->SharedSchema();
}

Result<std::shared_ptr<IndexMap>> RaftGroupMetadata::index_map(const TableId& table_id) const {
  DCHECK_NE(state_, kNotLoadedYet);
  const TableInfoPtr table_info =
      table_id.empty() ? primary_table_info() : VERIFY_RESULT(GetTableInfo(table_id));
  return table_info->index_map;
}

void RaftGroupMetadata::GetTableIdToSchemaVersionMap(
    TableIdToSchemaVersionMap* table_to_version) const {
  std::lock_guard lock(data_mutex_);
  for (const auto& table_id : GetAllColocatedTablesUnlocked()) {
    const TableInfoPtr table_info = CHECK_RESULT(GetTableInfoUnlocked(table_id));
    (*table_to_version)[table_id] = table_info->schema_version;
  }
}

SchemaVersion RaftGroupMetadata::primary_table_schema_version() const {
  return schema_version("");
}

SchemaVersion RaftGroupMetadata::schema_version(const TableId& table_id) const {
  DCHECK_NE(state_, kNotLoadedYet);
  const TableInfoPtr table_info = CHECK_RESULT(GetTableInfo(table_id));
  return table_info->schema_version;
}

Result<SchemaVersion> RaftGroupMetadata::schema_version(ColocationId colocation_id) const {
  DCHECK_NE(state_, kNotLoadedYet);
  auto colocation_it = kv_store_.colocation_to_table.find(colocation_id);
  if (colocation_it == kv_store_.colocation_to_table.end()) {
    return STATUS_FORMAT(NotFound, "Cannot find table info for colocation: $0", colocation_id);
  }
  return colocation_it->second->schema_version;
}

Result<SchemaVersion> RaftGroupMetadata::schema_version(const Uuid& cotable_id) const {
  DCHECK_NE(state_, kNotLoadedYet);
  if (cotable_id.IsNil()) {
    // Return the parent table schema version.
    return schema_version("");
  }

  auto res = GetTableInfo(cotable_id.ToHexString());
  if (!res.ok()) {
    return STATUS_FORMAT(
        NotFound, "Cannot find table info for: $0, raft group id: $1", cotable_id, raft_group_id_);
  }

  return res->get()->schema_version;
}

const std::string& RaftGroupMetadata::indexed_table_id(const TableId& table_id) const {
  DCHECK_NE(state_, kNotLoadedYet);
  static const std::string kEmptyString = "";
  std::lock_guard lock(data_mutex_);
  const TableInfoPtr table_info = table_id.empty() ?
      primary_table_info_unlocked() : CHECK_RESULT(GetTableInfoUnlocked(table_id));
  const auto* index_info = table_info->index_info.get();
  return index_info ? index_info->indexed_table_id() : kEmptyString;
}

bool RaftGroupMetadata::is_index(const TableId& table_id) const {
  return !indexed_table_id(table_id).empty();
}

bool RaftGroupMetadata::is_local_index(const TableId& table_id) const {
  DCHECK_NE(state_, kNotLoadedYet);
  std::lock_guard lock(data_mutex_);
  const TableInfoPtr table_info = table_id.empty() ?
      primary_table_info_unlocked() : CHECK_RESULT(GetTableInfoUnlocked(table_id));
  const auto* index_info = table_info->index_info.get();
  return index_info && index_info->is_local();
}

bool RaftGroupMetadata::is_unique_index(const TableId& table_id) const {
  DCHECK_NE(state_, kNotLoadedYet);
  std::lock_guard lock(data_mutex_);
  const TableInfoPtr table_info = table_id.empty() ?
      primary_table_info_unlocked() : CHECK_RESULT(GetTableInfoUnlocked(table_id));
  const auto* index_info = table_info->index_info.get();
  return index_info && index_info->is_unique();
}

std::vector<ColumnId> RaftGroupMetadata::index_key_column_ids(const TableId& table_id) const {
  DCHECK_NE(state_, kNotLoadedYet);
  std::lock_guard lock(data_mutex_);
  const TableInfoPtr table_info = table_id.empty() ?
      primary_table_info_unlocked() : CHECK_RESULT(GetTableInfoUnlocked(table_id));
  const auto* index_info = table_info->index_info.get();
  return index_info ? index_info->index_key_column_ids() : std::vector<ColumnId>();
}

bool RaftGroupMetadata::UsePartialRangeKeyIntents() const {
  return table_type() == TableType::PGSQL_TABLE_TYPE;
}

std::vector<TableId> RaftGroupMetadata::GetAllColocatedTables() const {
  std::lock_guard lock(data_mutex_);
  return GetAllColocatedTablesUnlocked();
}

std::vector<TableId> RaftGroupMetadata::GetAllColocatedTablesUnlocked() const {
  std::vector<TableId> table_ids;
  table_ids.reserve(kv_store_.tables.size());
  for (const auto& id_and_info : kv_store_.tables) {
    table_ids.emplace_back(id_and_info.first);
  }
  return table_ids;
}

size_t RaftGroupMetadata::GetColocatedTablesCount() const {
  DCHECK_NE(state_, kNotLoadedYet);
  std::lock_guard lock(data_mutex_);
  return kv_store_.tables.size();
}

void RaftGroupMetadata::IterateColocatedTables(
    std::function<void(const TableInfo&)> callback) const {
  DCHECK_NE(state_, kNotLoadedYet);
  CHECK(static_cast<bool>(callback));

  std::lock_guard lock(data_mutex_);
  for (const auto& it : kv_store_.tables) {
    callback(*CHECK_NOTNULL(it.second));
  }
}

std::unordered_map<TableId, ColocationId>
RaftGroupMetadata::GetAllColocatedTablesWithColocationId() const {
  DCHECK_NE(state_, kNotLoadedYet);

  std::lock_guard lock(data_mutex_);
  std::unordered_map<TableId, ColocationId> table_colocation_id_map;
  for (const auto& [id, info] : kv_store_.colocation_to_table) {
    table_colocation_id_map[info->table_id] = id;
  }
  return table_colocation_id_map;
}

std::vector<TableInfoPtr> RaftGroupMetadata::GetAllColocatedTableInfos() const {
  std::lock_guard lock(data_mutex_);
  return DoCollectTableInfos(kv_store_.tables);
}

std::vector<TableInfoPtr> RaftGroupMetadata::GetAllColocatedVectorIndexes() const {
  std::lock_guard lock(data_mutex_);
  return DoCollectTableInfos(
      kv_store_.tables, [](const auto& info) { return info->IsVectorIndex(); });
}

Status CheckCanServeTabletData(const RaftGroupMetadata& metadata) {
  auto data_state = metadata.tablet_data_state();
  if (!CanServeTabletData(data_state)) {
    return STATUS_FORMAT(
        IllegalState, "Tablet $0 data state not ready: $1", metadata.raft_group_id(),
        TabletDataState_Name(data_state));
  }
  return Status::OK();
}

OpId RaftGroupMetadata::LastFlushedChangeMetadataOperationOpId() const {
  // Since last_flushed_change_metadata_op_id_ is updated only after the superblock is persisted
  // to disk, flush_lock_ is not required to read it.
  std::lock_guard lock(data_mutex_);
  return last_flushed_change_metadata_op_id_;
}

OpId RaftGroupMetadata::TEST_LastAppliedChangeMetadataOperationOpId() const {
  std::lock_guard lock(data_mutex_);
  return last_applied_change_metadata_op_id_;
}

void RaftGroupMetadata::SetLastAppliedChangeMetadataOperationOpIdUnlocked(const OpId& op_id) {
  if (FLAGS_TEST_invalidate_last_change_metadata_op) {
    last_applied_change_metadata_op_id_ = OpId::Invalid();
    return;
  }
  if (op_id.valid()) {
    last_applied_change_metadata_op_id_ = op_id;
  }
}

void RaftGroupMetadata::SetLastAppliedChangeMetadataOperationOpId(const OpId& op_id) {
  std::lock_guard lock(data_mutex_);
  SetLastAppliedChangeMetadataOperationOpIdUnlocked(op_id);
}

void RaftGroupMetadata::OnChangeMetadataOperationAppliedUnlocked(const OpId& applied_op_id) {
  SetLastAppliedChangeMetadataOperationOpIdUnlocked(applied_op_id);
  if (applied_op_id.valid()) {
    // If min_unflushed_change_metadata_op_id_ == OpId::Max(), set it to applied_op_id.
    min_unflushed_change_metadata_op_id_ =
        std::min(min_unflushed_change_metadata_op_id_, applied_op_id);
  }
}

void RaftGroupMetadata::OnChangeMetadataOperationApplied(const OpId& applied_op_id) {
  std::lock_guard lock(data_mutex_);
  OnChangeMetadataOperationAppliedUnlocked(applied_op_id);
}

void RaftGroupMetadata::ResetMinUnflushedChangeMetadataOpIdUnlocked() {
  // On a flush, min_unflushed_change_metadata_op_id_ is reset to OpId::Max().
  min_unflushed_change_metadata_op_id_ = OpId::Max();
}

OpId RaftGroupMetadata::MinUnflushedChangeMetadataOpId() const {
  // flush_lock_ is required because min_unflushed_change_metadata_op_id_ is updated during
  // superblock flush.
  MutexLock l_flush(flush_lock_);
  std::lock_guard lock(data_mutex_);
  return min_unflushed_change_metadata_op_id_;
}

Status RaftGroupMetadata::SetVectorReverseMappingRepairPending(
    const TableId& table_id, bool pending) {
  std::lock_guard lock(data_mutex_);
  auto it = kv_store_.tables.find(table_id);
  if (it == kv_store_.tables.end()) {
    RETURN_TABLE_NOT_FOUND(table_id, kv_store_.tables);
  }
  if (it->second->vector_reverse_mapping_repair_pending == pending) {
    return Status::OK();
  }
  const auto& old_info = *it->second;
  auto new_info = std::make_shared<TableInfo>(old_info, old_info.schema());
  new_info->vector_reverse_mapping_repair_pending = pending;
  return SetTableInfoUnlocked(it, new_info);
}

namespace {

// Sets the index's birth_time (unless 0) and, if the index is in pending_state, marks its
// birth_time_state final. Each finalize path only clears its own pending state.
void FinalizeIndexBirthTime(
    TableInfo* table_info, uint64_t birth_time, IndexInfoPB::BirthTimeState pending_state) {
  IndexInfoPB index_info_pb;
  table_info->index_info->ToPB(&index_info_pb);
  if (birth_time != 0) {
    index_info_pb.set_birth_time(birth_time);
  }
  if (index_info_pb.birth_time_state() == pending_state) {
    index_info_pb.clear_birth_time_state();
    index_info_pb.clear_birth_time_pending_txn_id();
  }
  table_info->index_info.reset(new qlexpr::IndexInfo(index_info_pb, table_info->hybrid_time));
}

} // namespace

Status RaftGroupMetadata::OnBackfillDone(
    const TableId& table_id, uint64_t birth_time) {
  std::lock_guard lock(data_mutex_);
  return OnBackfillDoneUnlocked(table_id, birth_time);
}

Status RaftGroupMetadata::OnBackfillDone(
    const OpId& op_id, const TableId& table_id, uint64_t birth_time) {
  std::lock_guard lock(data_mutex_);
  RETURN_NOT_OK(OnBackfillDoneUnlocked(table_id, birth_time));
  OnChangeMetadataOperationAppliedUnlocked(op_id);
  return Status::OK();
}

Status RaftGroupMetadata::ApplyIndexBackfillOrderingGenerationOp(
    const OpId& op_id, const TableId& table_id, ActivateGeneration activate,
    HybridTime retention_barrier_ht, HybridTime backfill_read_ht,
    uint32_t write_id_floor_version,
    int64_t released_marked_write_watermark) {
  std::lock_guard lock(data_mutex_);
  // Apply never rejects: a non-OK status from a replicated apply is fatal, and these ops are
  // validated pre-Raft on the leader (the admin handler refuses an activation under a
  // different table's active generation). A mismatch that still reaches apply -- two leaders'
  // submissions racing, or a stale op -- is logged and left alone: the first owner keeps its
  // generation, and the other index's marked writes fail the table check on their own path.
  const auto& current = index_backfill_ordering_generation_;
  if (current.active && current.table_id != table_id) {
    LOG_WITH_PREFIX(WARNING)
        << "Ignoring index-backfill ordering-generation " << (activate ? "activation" : "release")
        << " for table " << table_id << ": the tablet holds an active generation for table "
        << current.table_id << " (op " << op_id << ")";
    OnChangeMetadataOperationAppliedUnlocked(op_id);
    return Status::OK();
  }
  if (activate) {
    // The base is the activation operation's own Raft index: replicas and WAL replay derive it
    // identically, and every marked write appended after this op necessarily carries a higher
    // index. Re-activation (e.g. a backfill job resumed after master failover) is idempotent --
    // the base moves to the newer op's index, which only tightens the constraint.
    index_backfill_ordering_generation_ = IndexBackfillOrderingGeneration {
        .active = true,
        .table_id = table_id,
        .base_op_index = op_id.index,
        .retention_barrier_ht = retention_barrier_ht,
        .backfill_read_ht = backfill_read_ht,
        .write_id_floor_version = write_id_floor_version,
    };
  } else {
    // Release keeps only the watermark (the highest marked-write index applied so far), so
    // the downgrade fence can prove "no marked WAL entry above the flushed frontier" from
    // this field alone. Idempotent release (the funnel is at-least-once) can only move the
    // watermark up, which stays correct.
    IndexBackfillOrderingGeneration released;
    released.released_marked_write_watermark = released_marked_write_watermark;
    index_backfill_ordering_generation_ = released;
  }
  NotifyIndexBackfillOrderingGenerationListenerUnlocked();
  // Advance the change-metadata replay marker with the flush below (mirrors OnBackfillDone);
  // without it the op would replay on every bootstrap until some later ChangeMetadata flush.
  OnChangeMetadataOperationAppliedUnlocked(op_id);
  return Status::OK();
}

Status RaftGroupMetadata::OnBackfillDoneUnlocked(
    const TableId& table_id, uint64_t birth_time) {
  if (FLAGS_TEST_skip_metadata_backfill_done) {
    LOG_WITH_PREFIX(INFO) << "Skipping RaftGroupMetadata::OnBackfillDoneUnlocked()";
    return Status::OK();
  }

  TableId target_table_id = table_id.empty() ? primary_table_id_ : table_id;
  auto it = kv_store_.tables.find(target_table_id);
  if (it == kv_store_.tables.end()) {
    RETURN_TABLE_NOT_FOUND(table_id, kv_store_.tables);
  }

  Schema new_schema = it->second->schema();
  new_schema.SetRetainDeleteMarkers(false);

  TableInfoPtr new_table_info = std::make_shared<TableInfo>(*it->second, new_schema);

  if (new_table_info->index_info) {
    // BackfillDone is also sent to nonconcurrently built indexes (e.g. when an online schema change
    // releases its delete-marker pin), so leave BIRTH_TIME_PENDING_DDL_COMMIT alone.
    FinalizeIndexBirthTime(
        new_table_info.get(), birth_time, IndexInfoPB::BIRTH_TIME_PENDING_BACKFILL);
  }
  VLOG_WITH_PREFIX(1) << raft_group_id_ << " Updating table " << target_table_id
                      << " to Schema version " << new_table_info->schema_version
                      << " from \n" << AsString(it->second)
                      << " to \n" << AsString(new_table_info);
  return SetTableInfoUnlocked(it, std::move(new_table_info));
}

Status RaftGroupMetadata::OnNonConcurrentIndexDone(const TableId& table_id, uint64_t birth_time) {
  std::lock_guard lock(data_mutex_);
  return OnNonConcurrentIndexDoneUnlocked(table_id, birth_time);
}

Status RaftGroupMetadata::OnNonConcurrentIndexDone(
    const OpId& op_id, const TableId& table_id, uint64_t birth_time) {
  std::lock_guard lock(data_mutex_);
  RETURN_NOT_OK(OnNonConcurrentIndexDoneUnlocked(table_id, birth_time));
  OnChangeMetadataOperationAppliedUnlocked(op_id);
  return Status::OK();
}

Status RaftGroupMetadata::OnNonConcurrentIndexDoneUnlocked(
    const TableId& table_id, uint64_t birth_time) {
  if (FLAGS_TEST_skip_metadata_non_concurrent_index_done) {
    LOG_WITH_PREFIX(INFO) << "Skipping RaftGroupMetadata::OnNonConcurrentIndexDoneUnlocked()";
    return Status::OK();
  }

  TableId target_table_id = table_id.empty() ? primary_table_id_ : table_id;
  auto it = kv_store_.tables.find(target_table_id);
  if (it == kv_store_.tables.end()) {
    RETURN_TABLE_NOT_FOUND(table_id, kv_store_.tables);
  }
  if (!it->second->index_info) {
    // Not expected: the master only sends this for index tables. Failing a replicated operation
    // is fatal, so just ignore it.
    LOG_WITH_PREFIX(DFATAL) << "Ignoring non-concurrent index done for non-index table "
                            << target_table_id;
    return Status::OK();
  }

  // Unlike OnBackfillDoneUnlocked, this does not touch retain_delete_markers: the index was built
  // inline, not backfilled.
  TableInfoPtr new_table_info = std::make_shared<TableInfo>(*it->second, it->second->schema());
  FinalizeIndexBirthTime(
      new_table_info.get(), birth_time, IndexInfoPB::BIRTH_TIME_PENDING_DDL_COMMIT);
  VLOG_WITH_PREFIX(1) << raft_group_id_ << " Finalizing birth time of index " << target_table_id
                      << ": " << AsString(new_table_info);
  return SetTableInfoUnlocked(it, std::move(new_table_info));
}

Status RaftGroupMetadata::SetTableInfoUnlocked(
    const TableInfoMap::iterator& it, const TableInfoPtr& new_table_info) {
  // Validate before replacing anything: installing new_table_info in tables but not in
  // colocation_to_table would leave a context that NotifyTableTombstoneWritten never reaches.
  if (new_table_info->schema().has_colocation_id()) {
    const auto colocation_id = new_table_info->schema().colocation_id();
    auto table_it = kv_store_.colocation_to_table.find(colocation_id);
    RSTATUS_DCHECK(table_it != kv_store_.colocation_to_table.end(), NotFound,
        Format("Could not find table $0 (colocation_id=$1) in colocation_to_table map",
        new_table_info->table_id, colocation_id));
    RSTATUS_DCHECK(
        table_it->second->schema().has_colocation_id(), Corruption,
        Format("Table $0 expected to have colocation id", new_table_info->table_id));
    RSTATUS_DCHECK(
        table_it->second->schema().colocation_id() == colocation_id,
        Corruption,
        Format("Table $0 colocation id mismatch: $1 vs $2", new_table_info->table_id,
               colocation_id, table_it->second->schema().colocation_id()));
    table_it->second = new_table_info;
  }
  it->second = new_table_info;
  return Status::OK();
}

bool RaftGroupMetadata::OnPostSplitCompactionDone() {
  std::lock_guard lock(data_mutex_);
  bool updated = false;

  if (!kv_store_.rocksdb_parent_data_compacted) {
    kv_store_.rocksdb_parent_data_compacted = true;
    updated = true;
  }

  if (kv_store_.post_split_compaction_file_number_upper_bound != 0) {
    kv_store_.post_split_compaction_file_number_upper_bound = 0;
    updated = true;
  }

  return updated;
}

std::string RaftGroupMetadata::intents_rocksdb_dir() const {
  return docdb::GetStorageDir(kv_store_.rocksdb_dir, docdb::kIntentsDirName);
}

std::string RaftGroupMetadata::snapshots_dir() const {
  return docdb::GetStorageDir(kv_store_.rocksdb_dir, docdb::kSnapshotsDirName);
}

std::string RaftGroupMetadata::vector_index_dir(
    const PgVectorIdxOptionsPB& vector_index_options) const {
  return docdb::GetStorageDir(
      kv_store_.rocksdb_dir, docdb::GetVectorIndexStorageName(vector_index_options));
}

std::vector<std::string> RaftGroupMetadata::vector_index_dirs() const {
  const auto infos = GetAllColocatedVectorIndexes();
  std::vector<std::string> result;
  result.reserve(infos.size());
  for (const auto& info : infos) {
    result.push_back(vector_index_dir(info->index_info->vector_idx_options()));
  }
  return result;
}

void RaftGroupMetadata::DeleteUnlistedVectorIndexStorages(
    const std::vector<std::string>& storage_names) const {
  if (storage_names.empty()) {
    return;
  }
  auto* env = fs_manager_->env();
  const auto listed_dirs_list = vector_index_dirs();
  const std::unordered_set<std::string> listed_dirs(
      listed_dirs_list.begin(), listed_dirs_list.end());
  for (const auto& storage_name : storage_names) {
    if (!storage_name.starts_with(docdb::kVectorIndexDirPrefix)) {
      continue;
    }
    auto dir = docdb::GetStorageDir(kv_store_.rocksdb_dir, storage_name);
    // A removal mark is deleted with its storage, after it.
    if (auto marked_dir = docdb::StorageOfRemovedVectorIndexMark(dir)) {
      dir = std::move(*marked_dir);
    }
    if (listed_dirs.contains(dir)) {
      continue;
    }
    LOG_IF_WITH_PREFIX(INFO, env->DirExists(dir))
        << "Deleting storage of vector index not in the tablet: " << dir;
    auto status = docdb::DeleteVectorIndexStorage(*env, dir);
    LOG_IF_WITH_PREFIX(WARNING, !status.ok())
        << "Failed to delete vector index storage " << dir << ": " << status;
  }
}

docdb::KeyBounds RaftGroupMetadata::MakeKeyBounds() const {
  return docdb::KeyBounds(kv_store_.lower_bound_key, kv_store_.upper_bound_key);
}

Result<docdb::EncodedPartitionBounds> RaftGroupMetadata::MakeEncodedPartitionBounds() const {
  const auto partition_schema = RaftGroupMetadata::partition_schema();
  const auto partition = RaftGroupMetadata::partition();
  return docdb::EncodedPartitionBounds{
      .start_key = KeyBuffer(VERIFY_RESULT(
          partition_schema->GetEncodedPartitionKey(partition->partition_key_start()))),
      .end_key = KeyBuffer(
          VERIFY_RESULT(partition_schema->GetEncodedPartitionKey(partition->partition_key_end()))),
  };
}

} // namespace yb::tablet
