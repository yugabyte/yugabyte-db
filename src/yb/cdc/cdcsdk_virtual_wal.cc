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
#include <optional>
#include <string>

#include "yb/cdc/cdc_state_table.h"
#include "yb/cdc/cdcsdk_virtual_wal.h"
#include "yb/cdc/xrepl_stream_metadata.h"

#include "yb/client/client.h"
#include "yb/common/entity_ids.h"

#include "yb/master/sys_catalog_constants.h"

#include "yb/util/backoff_waiter.h"
#include "yb/util/status_format.h"

// TODO(22655): Remove the below macro once YB_LOG_EVERY_N_SECS_OR_VLOG() is fixed.
#define YB_CDC_LOG_WITH_PREFIX_EVERY_N_SECS_OR_VLOG(oss, n_secs, verbose_level) \
  do { \
    if (VLOG_IS_ON(verbose_level)) { \
      switch (verbose_level) { \
        case 1: \
          VLOG_WITH_PREFIX(1) << (oss).str(); \
          break; \
        case 2: \
          VLOG_WITH_PREFIX(2) << (oss).str(); \
          break; \
        case 3: \
          VLOG_WITH_PREFIX(3) << (oss).str(); \
          break; \
        case 4: \
          VLOG_WITH_PREFIX(4) << (oss).str(); \
          break; \
        default: \
          LOG(INFO) << (oss).str(); \
          break; \
      } \
    } else { \
      YB_LOG_WITH_PREFIX_EVERY_N_SECS(INFO, n_secs) << (oss).str(); \
    } \
  } while (0)

DEFINE_RUNTIME_uint32(cdcsdk_vwal_tablets_to_poll_batch_size, 200,
    "The maximum number of tablets to poll in a single GetConsistentChanges call. If there are "
    "more tablets to be polled, then an empty response is sent in current call.");

DEFINE_RUNTIME_uint32(cdcsdk_max_consistent_records, 500,
    "Controls the maximum number of records sent in GetConsistentChanges response. Only used when "
    "cdc_vwal_use_byte_threshold_for_consistent_changes flag is set to false.");

DEFINE_RUNTIME_uint64(cdcsdk_publication_list_refresh_interval_secs, 900 /* 15 mins */,
    "Interval in seconds at which the table list in the publication will be refreshed");

DEFINE_RUNTIME_uint64(cdcsdk_vwal_getchanges_resp_max_size_bytes, 4_MB,
    "Max size (in bytes) of GetChanges response for all GetChanges requests sent "
    "from Virtual WAL.");

DEFINE_test_flag(bool, cdcsdk_use_microseconds_refresh_interval, false,
    "Used in tests to simulate commit time ties of publication refresh record with transactions. "
    "When this flag is set to true the value of FLAGS_cdcsdk_publication_list_refresh_interval_secs"
    " will be ignored and publication refresh interval will be set to "
    "cdcsdk_publication_list_refresh_interval_micros.");

DEFINE_test_flag(uint64, cdcsdk_publication_list_refresh_interval_micros, 300000000 /* 5 minutes */,
    "Interval in micro seconds at which the table list in the publication will be refreshed. This "
    "will be used only when cdcsdk_use_microseconds_refresh_interval is set to true");

DEFINE_test_flag(uint64, cdcsdk_publication_list_refresh_interval_ht_delta, 0,
    "When non-zero, the publication refresh interval is this raw HybridTime delta and the interval "
    "flags above are ignored. Unlike a microseconds based interval, this lets tests place the "
    "publication refresh record exactly at a transaction's commit time, including its logical "
    "component.");

DEFINE_RUNTIME_bool(cdcsdk_enable_dynamic_table_support, true,
    "This flag can be used to switch the dynamic addition of tables ON or OFF.");

DEFINE_RUNTIME_bool(cdc_use_byte_threshold_for_vwal_changes, true,
    "This controls the size of GetConsistentChanges RPC response. If true, records will be limited "
    "by cdc_stream_records_threshold_size_bytes flag. If false, records will be limited by "
    "cdcsdk_max_consistent_records flag.");
TAG_FLAG(cdc_use_byte_threshold_for_vwal_changes, advanced);

DEFINE_RUNTIME_uint64(cdcsdk_update_restart_time_interval_secs, 60 /* 1 min */,
    "We will check if the restart lsn is equal to the last shipped lsn periodically and move the "
    "restart time forward. This flag determines the periodicity of this operation.");
TAG_FLAG(cdcsdk_update_restart_time_interval_secs, advanced);

DEFINE_RUNTIME_bool(cdcsdk_update_restart_time_when_nothing_to_stream, true,
    "When this flag is enabled, the restart time would be moved forward to the commit time of the "
    "most recently popped COMMIT / SAFEPOINT record from the priority queue iff restart lsn is "
    "equal to the last shipped lsn");
TAG_FLAG(cdcsdk_update_restart_time_when_nothing_to_stream, advanced);

DEFINE_test_flag(uint32, cdcsdk_vwal_getchanges_rpc_delay_ms, 0,
    "Delay in milliseconds to simulate a slow GetChanges RPC call.");

DEFINE_test_flag(uint64, cdcsdk_vwal_round_up_commit_time_usec, 0,
    "When positive, the virtual WAL rounds the commit time of every transaction record (BEGIN, "
    "COMMIT, DML) from a user tablet up to a multiple of this many microseconds, so that "
    "transactions committing within one such window are streamed as one transaction, as "
    "transactions committing at the same hybrid time are.");

DEFINE_RUNTIME_bool(cdc_skip_unqualified_tables_for_polling, false,
    "When enabled, VWAL will skip adding expired / not-of-interest tables to the polling list.");

DECLARE_uint64(cdc_stream_records_threshold_size_bytes);
DECLARE_bool(ysql_yb_enable_consistent_replication_from_hash_range);
DECLARE_bool(ysql_yb_enable_implicit_dynamic_tables_logical_replication);
DECLARE_bool(enable_table_rewrite_for_cdcsdk_table);
DECLARE_bool(cdc_enable_local_rpc_in_virtual_wal);
DECLARE_bool(ysql_yb_enable_replication_slot_transactional_ddl);

namespace yb::cdc {

namespace {

// Look up a pg_catalog column by name.
#define DEFINE_GET_PG_CATALOG_COLUMN(Type, type_name, capitalize_type_name) \
  std::optional<Type> GetPgCatalog##capitalize_type_name##Column( \
      const RowMessage& row_message, const std::string& col_name, bool use_new_tuple) { \
    const auto& tuple = use_new_tuple ? row_message.new_tuple() : row_message.old_tuple(); \
    for (const auto& col : tuple) { \
      if (col.has_column_name() && col.column_name() == col_name && col.has_pg_catalog_value() && \
          col.pg_catalog_value().has_##type_name##_value()) { \
        return col.pg_catalog_value().type_name##_value(); \
      } \
    } \
    return std::nullopt; \
  }

DEFINE_GET_PG_CATALOG_COLUMN(uint32_t, uint32, Uint32)
// Protobuf represents int8 as int32.
DEFINE_GET_PG_CATALOG_COLUMN(int32_t, int8, Int8)

#undef DEFINE_GET_PG_CATALOG_COLUMN

}  // namespace

using RecordInfo = CDCSDKVirtualWAL::RecordInfo;
using TabletRecordInfoPair = CDCSDKVirtualWAL::TabletRecordInfoPair;

CDCSDKVirtualWAL::CDCSDKVirtualWAL(
    CDCServiceImpl* cdc_service, const xrepl::StreamId& stream_id, const uint64_t session_id,
    ReplicationSlotLsnType lsn_type, const uint64_t consistent_snapshot_time)
    : cdc_service_(cdc_service),
      stream_id_(stream_id),
      vwal_session_id_(session_id),
      log_prefix_(Format("VWAL [$0:$1]: ", stream_id_, vwal_session_id_)),
      slot_lsn_type_(lsn_type),
      consistent_snapshot_time_(consistent_snapshot_time) {}

std::string CDCSDKVirtualWAL::LogPrefix() const {
  return log_prefix_;
}

std::string CDCSDKVirtualWAL::GetChangesRequestInfo::ToString() const {
  std::string result = Format("from_op_id: $0", from_op_id);
  result += Format(", key: $0", key);
  result += Format(", write_id: $0", write_id);
  result += Format(", safe_hybrid_time: $0", safe_hybrid_time);
  result += Format(", wal_segment_index: $0", wal_segment_index);
  result += Format(", max_index_in_sort_window: $0", max_index_in_sort_window);

  return result;
}

std::string CDCSDKVirtualWAL::LastSentGetChangesRequestInfo::ToString() const {
  std::string result = Format("from_op_id: $0", from_op_id);
  result += Format(", safe_hybrid_time: $0", safe_hybrid_time);

  return result;
}

bool CDCSDKVirtualWAL::IsTabletEligibleForVWAL(
    const std::string& tablet_id, const PartitionPB& tablet_partition_pb) {
  dockv::Partition tablet_partition;
  dockv::Partition::FromPB(tablet_partition_pb, &tablet_partition);
  const auto tablet_start_hash_range = tablet_partition.GetKeyStartAsHashCode();
  VLOG_WITH_PREFIX(1) << "tablet " << tablet_id << " has start range: " << tablet_start_hash_range;
  return (tablet_start_hash_range >= slot_hash_range_->start_range) &&
         (tablet_start_hash_range < slot_hash_range_->end_range);
}

Status CDCSDKVirtualWAL::CheckHashRangeConstraints(const CDCStateTableEntry& slot_entry) {
  // If the slot was started with hash range constraints for the 1st time, persist the hash range in
  // slot's cdc_state entry so that on a restart, we can compare the original hash range with
  // provided hash range.
  RSTATUS_DCHECK_GT(
      *slot_entry.record_id_commit_time, 0, NotFound,
      Format(
          "Couldnt find unique record Id's commit_time on the slot's cdc_state entry for "
          "stream_id: $0",
          stream_id_));
  auto slot_restart_time = *slot_entry.record_id_commit_time;
  if (slot_entry.start_hash_range.has_value() && slot_entry.end_hash_range.has_value()) {
    auto original_start_hash_range = *slot_entry.start_hash_range;
    auto original_end_hash_range = *slot_entry.end_hash_range;
    RSTATUS_DCHECK_EQ(
        slot_hash_range_ != nullptr, true, IllegalState,
        Format(
            "Slot only meant to be used for the hash range - [$0, $1]. Please provide hash range "
            "with START_REPLICATION command.",
            original_start_hash_range, original_end_hash_range));
    if (slot_hash_range_->start_range != original_start_hash_range ||
        slot_hash_range_->end_range != original_end_hash_range) {
      return STATUS_FORMAT(
          IllegalState, Format(
                            "Slot hash range should remain unchanged. Original hash range - [$0, "
                            "$1], Provided hash range - [$2,$3]",
                            original_start_hash_range, original_end_hash_range,
                            slot_hash_range_->start_range, slot_hash_range_->end_range));
    }
  } else if (slot_hash_range_ && slot_restart_time == consistent_snapshot_time_) {
    // Note: Slot can be restarted with hash range constraints if it had no constraints initially,
    // but only if it remain upolled or received no acknowledgments in its first run.
    CDCStateTableEntry entry(kCDCSDKSlotEntryTabletId, stream_id_);
    entry.start_hash_range = slot_hash_range_->start_range;
    entry.end_hash_range = slot_hash_range_->end_range;
    LOG_WITH_PREFIX(INFO) << "Updating slot entry in cdc_state with start_hash_range: "
                          << slot_hash_range_->start_range
                          << ", end_hash_range: " << slot_hash_range_->end_range;
    RETURN_NOT_OK(cdc_service_->cdc_state_table_->UpdateEntries({entry}));
  }

  return Status::OK();
}

Status CDCSDKVirtualWAL::InitVirtualWALInternal(
    std::unordered_set<TableId> table_list,
    const std::unordered_map<uint32_t, uint32_t>& oid_to_relfilenode, const HostPort hostport,
    const CoarseTimePoint deadline, std::unique_ptr<ReplicationSlotHashRange> slot_hash_range,
    const std::unordered_set<uint32_t>& publications_list, bool pub_all_tables,
    const std::unordered_set<uint32_t>& parent_partition_table_oids,
    bool parent_partition_table_oids_known) {
  DCHECK_EQ(publication_table_list_.size(), 0);
  LOG_WITH_PREFIX(INFO) << "Publication table list: " << AsString(table_list);
  auto slot_entry_opt = VERIFY_RESULT(cdc_service_->cdc_state_table_->TryFetchEntry(
      {kCDCSDKSlotEntryTabletId, stream_id_}, CDCStateTableEntrySelector().IncludeData()));
  SCHECK_FORMAT(
      slot_entry_opt, NotFound,
      "CDC State Table entry for the replication slot with stream_id $0 not found", stream_id_);

  if (FLAGS_ysql_yb_enable_consistent_replication_from_hash_range && slot_hash_range) {
    slot_hash_range_ = std::move(slot_hash_range);
    LOG_WITH_PREFIX(INFO) << "Slot provided with start_hash_range: "
                          << slot_hash_range_->start_range
                          << ", end_hash_range: " << slot_hash_range_->end_range;
    RETURN_NOT_OK(CheckHashRangeConstraints(*slot_entry_opt));
  }
  auto stream = VERIFY_RESULT(cdc_service_->GetStream(stream_id_));
  const auto slot_name = stream->GetReplicationSlotName();
  RSTATUS_DCHECK(
      slot_name, IllegalState, Format("Stream $0 has no replication slot name", stream_id_));
  SCHECK_FORMAT(
      !stream->IsPausedForUpgrade(), IllegalState,
      "Replication slot $0 is paused for conversion to an implicit slot. Run 'yb-admin "
      "prepare_replication_slots_for_transactional_ddl' after finalizing the upgrade to convert "
      "it, or 'yb-admin release_replication_slot $0' to stream it without converting it",
      *slot_name);
  SCHECK_FORMAT(
      !stream->IsUnusableWithTransactionalDdl(), IllegalState,
      "Replication slot $0 is unusable with transactional DDL replication, as it wasn't paused "
      "for conversion to an implicit slot. Create a new replication slot",
      *slot_name);

  detect_publication_changes_implicitly_ =
      stream->GetDetectPublicationChangesImplicitly().value_or(false);
  if (!detect_publication_changes_implicitly_) {
    if (auto stop_time = stream->GetImplicitConversionBarrierTime()) {
      implicit_conversion_stop_time_ = *stop_time;
      LOG_WITH_PREFIX(INFO) << "Replication slot " << *slot_name << " has a catalog barrier, so "
                            << "no change committed after " << implicit_conversion_stop_time_
                            << " is shipped";
    }
  }
  if (detect_publication_changes_implicitly_ &&
      !FLAGS_ysql_yb_enable_implicit_dynamic_tables_logical_replication) {
    return STATUS_FORMAT(
        IllegalState,
        "Cannot stream using a slot which has detect_publication_changes_implicitly set to true "
        "while the flag ysql_yb_enable_implicit_dynamic_tables_logical_replication is disabled.");
  }

  if (detect_publication_changes_implicitly_ && !stream->IsNotificationSlot() &&
      FLAGS_ysql_yb_enable_replication_slot_transactional_ddl) {
    const auto database_oid = VERIFY_RESULT(GetPgsqlDatabaseOid(stream->GetNamespaceId()));
    const auto stream_table_ids = stream->GetTableIds();
    for (const auto table_oid : kTxnDdlCatalogTableOids) {
      SCHECK_FORMAT(
          std::ranges::find(stream_table_ids, GetPgsqlTableId(database_oid, table_oid)) !=
              stream_table_ids.end(),
          IllegalState,
          "Replication slot $0 lacks the catalog tables used to decode transactional DDL. Stop "
          "its consumer and run 'yb-admin prepare_replication_slots_for_transactional_ddl $0'",
          *slot_name);
    }
  }

  if (detect_publication_changes_implicitly_) {
    pub_all_tables_ = pub_all_tables;
    publications_list_ = std::move(publications_list);
    // parent_partition_table_oids is a const reference; std::move would still copy.
    parent_partition_table_oids_ = parent_partition_table_oids;
    parent_partition_table_oids_known_ = parent_partition_table_oids_known;

    // Add the PG catalog tables to the table_list.
    auto namespace_id = stream->GetNamespaceId();
    pg_database_oid_ = VERIFY_RESULT(GetPgsqlDatabaseOid(namespace_id));
    pg_class_table_id_ = GetPgsqlTableId(pg_database_oid_, kPgClassTableOid);
    pg_publication_rel_table_id_ = GetPgsqlTableId(pg_database_oid_, kPgPublicationRelOid);
    pg_inherits_table_id_ = GetPgsqlTableId(pg_database_oid_, kPgInheritsOid);
    pg_replication_origin_table_id_ = GetPgsqlTableId(kTemplate1Oid, kPgReplicationOriginOid);
    pg_publication_table_id_ = GetPgsqlTableId(pg_database_oid_, kPgPublicationOid);

    table_list.emplace(pg_class_table_id_);
    table_list.emplace(pg_publication_rel_table_id_);
    table_list.emplace(pg_replication_origin_table_id_);
    table_list.emplace(pg_publication_table_id_);
    if (FLAGS_ysql_yb_enable_replication_slot_transactional_ddl) {
      pg_attribute_table_id_ = GetPgsqlTableId(pg_database_oid_, kPgAttributeTableOid);
      table_list.emplace(pg_attribute_table_id_);
      pg_namespace_table_id_ = GetPgsqlTableId(pg_database_oid_, kPgNamespaceTableOid);
      table_list.emplace(pg_namespace_table_id_);
      pg_publication_rel_prpubid_index_table_id_ =
          GetPgsqlTableId(pg_database_oid_, kPgPublicationRelPrpubidIndexOid);
      table_list.emplace(pg_publication_rel_prpubid_index_table_id_);
    }

    // Poll pg_inherits only for non-ALL-TABLES streams created with it, from a new walsender.
    if (parent_partition_table_oids_known_ && !pub_all_tables_) {
      const auto stream_table_ids = stream->GetTableIds();
      poll_pg_inherits_ =
          std::ranges::find(stream_table_ids, pg_inherits_table_id_) != stream_table_ids.end();
      if (poll_pg_inherits_) {
        table_list.emplace(pg_inherits_table_id_);
      } else {
        LOG_WITH_PREFIX(INFO)
            << "pg_inherits is not in stream metadata; partition ATTACH/DETACH will not "
            << "be detected for this stream";
      }
    }

    VLOG_WITH_PREFIX(1) << "Successfully added the catalog tables pg_class"
                        << (FLAGS_ysql_yb_enable_replication_slot_transactional_ddl
                                ? ", pg_attribute, pg_namespace, pg_publication_rel_prpubid_index"
                                : "")
                        << ", pg_publication_rel, pg_replication_origin, pg_publication"
                        << (poll_pg_inherits_ ? ", pg_inherits" : "")
                        << " to the polling list.";
  }

  if (FLAGS_enable_table_rewrite_for_cdcsdk_table) {
    oid_to_relfilenode_ = std::move(oid_to_relfilenode);
  }

  for (const auto& table_id : table_list) {
    // TODO: Make parallel calls or introduce a batch GetTabletListToPoll API in CDC which takes a
    // list of tables and provide the information in one shot.
    auto s = GetTabletListAndCheckpoint(table_id, hostport, deadline);
    if (!s.ok()) {
      s = s.CloneAndPrepend(Format(
          "Error fetching tablet list & checkpoints for table_id $0: $1", table_id));
      LOG_WITH_PREFIX(WARNING) << s;
      return s;
    }
    publication_table_list_.insert(table_id);
  }

  auto s = InitLSNAndTxnIDGenerators(*slot_entry_opt);
  if (!s.ok()) {
    s = s.CloneAndPrepend(Format(
          "Init LSN & TxnID generators failed for stream_id: $0", stream_id_));
    LOG_WITH_PREFIX(DFATAL) << s;
    return s;
  }

  s = CreatePublicationRefreshTabletQueue();
  if (!s.ok()) {
    s = s.CloneAndPrepend("Could not create and initialize Publication Refresh Tablet Queue");
    LOG_WITH_PREFIX(DFATAL) << s;
    return s;
  }

  std::ostringstream oss;
  oss << "Initialised Virtual WAL with tablet queues : " << tablet_queues_.size()
      << ", LSN & txnID generator initialised with LSN : " << last_seen_lsn_
      << ", txnID: " << last_seen_txn_id_
      << ", commit_time: " << last_seen_unique_record_id_->GetCommitTime()
      << ", last_pub_refresh_time: " << last_pub_refresh_time
      << ", last_decided_pub_refresh_time: " << last_decided_pub_refresh_time.first << " - "
      << (last_decided_pub_refresh_time.second ? "true" : "false")
      << ", pub_refresh_times: " << AsString(pub_refresh_times);

  if (slot_hash_range_) {
    oss << ", start_hash_range: " << slot_hash_range_->start_range
        << ", end_hash_range: " << slot_hash_range_->end_range;
  }

  LOG_WITH_PREFIX(INFO) << oss.str();

  return Status::OK();
}

Status CDCSDKVirtualWAL::ValidateTabletListCoverage(
    const TableId& table_id, const GetTabletListToPollForCDCResponsePB& resp) const {
  // Uncovered key range is [gap_start_key, gap_end_key) where an empty key denotes the start / end
  // of the hash range. Error unless it lies entirely outside the slot's hash range.
  auto check_gap = [&](const std::string& gap_start_key, const std::string& gap_end_key) -> Status {
    if (FLAGS_ysql_yb_enable_consistent_replication_from_hash_range && slot_hash_range_) {
      constexpr uint32_t kHashRangeEnd = std::numeric_limits<uint16_t>::max() + 1;
      const uint32_t gap_start_hash =
          gap_start_key.empty() ? 0
                                : dockv::PartitionSchema::DecodeMultiColumnHashValue(gap_start_key);
      const uint32_t gap_end_hash =
          gap_end_key.empty() ? kHashRangeEnd
                              : dockv::PartitionSchema::DecodeMultiColumnHashValue(gap_end_key);
      if (gap_start_hash >= slot_hash_range_->end_range ||
          gap_end_hash <= slot_hash_range_->start_range) {
        return Status::OK();
      }
    }
    return STATUS_FORMAT(
        TryAgain, "Tablets of table $0 covering the key range [0x$1, 0x$2) are not pollable yet",
        table_id, Slice(gap_start_key).ToDebugHexString(), Slice(gap_end_key).ToDebugHexString());
  };

  std::vector<std::pair<std::string, std::string>> ranges;
  ranges.reserve(resp.tablet_checkpoint_pairs_size());
  for (const auto& tablet_checkpoint_pair : resp.tablet_checkpoint_pairs()) {
    const auto& partition = tablet_checkpoint_pair.tablet_locations().partition();
    ranges.emplace_back(partition.partition_key_start(), partition.partition_key_end());
  }
  std::sort(ranges.begin(), ranges.end());

  std::string uncovered_key_start = "";
  // Each range is [start_key, end_key).
  for (const auto& [start_key, end_key] : ranges) {
    if (start_key > uncovered_key_start) {
      RETURN_NOT_OK(check_gap(uncovered_key_start, start_key));
    }
    if (end_key.empty()) {
      return Status::OK();
    }
    uncovered_key_start = std::max(uncovered_key_start, end_key);
  }
  return check_gap(uncovered_key_start, "");
}

Status CDCSDKVirtualWAL::GetTabletListAndCheckpoint(
    const TableId table_id, const HostPort hostport, const CoarseTimePoint deadline,
    const TabletId& parent_tablet_id, uint64_t min_safe_hybrid_time) {
  GetTabletListToPollForCDCRequestPB req;
  GetTabletListToPollForCDCResponsePB resp;
  auto table_info = req.mutable_table_info();
  table_info->set_stream_id(stream_id_.ToString());
  table_info->set_table_id(table_id);
  // parent_tablet_id will be non-empty in case of tablet split.
  if (!parent_tablet_id.empty()) {
    req.set_tablet_id(parent_tablet_id);
  }

  auto cdc_proxy = GetCDCServiceProxy(hostport);
  rpc::RpcController rpc;
  rpc.set_deadline(deadline);
  auto s = cdc_proxy->GetTabletListToPollForCDC(req, &resp, &rpc);
  if (!s.ok()) {
    LOG_WITH_PREFIX(WARNING) << s.ToString();
    RETURN_NOT_OK(s);
  } else {
    if (resp.has_error()) {
      LOG_WITH_PREFIX(WARNING) << StatusFromPB(resp.error().status()).ToString();
      RETURN_NOT_OK(StatusFromPB(resp.error().status()));
    } else {
      if (!parent_tablet_id.empty() && resp.tablet_checkpoint_pairs_size() != 2) {
        // parent_tablet_id will be non-empty in case of tablet-splits. In this case, we expect to
        // receive two children tablets.
        std::string error_msg = Format(
            "GetTabletListToPollForCDC didnt return two children tablets for tablet_id: $0",
            parent_tablet_id);
        LOG_WITH_PREFIX(WARNING) << error_msg;
        return STATUS_FORMAT(NotFound, error_msg);
      }
    }
  }

  // parent_tablet_id will be non-empty in case of tablet split. Hence, add children tablet entries
  // in all relevant maps & then remove parent tablet's entry from all relevant maps.
  if (!parent_tablet_id.empty()) {
    std::vector<std::pair<TabletId, GetChangesRequestInfo>> children_tablet_to_next_req_info;
    for (const auto& tablet_checkpoint_pair : resp.tablet_checkpoint_pairs()) {
      auto tablet_id = tablet_checkpoint_pair.tablet_locations().tablet_id();
      auto checkpoint = tablet_checkpoint_pair.cdc_sdk_checkpoint();
      GetChangesRequestInfo info;
      info.from_op_id = OpId::FromPB(checkpoint);
      info.write_id = checkpoint.write_id();
      info.safe_hybrid_time = checkpoint.snapshot_time();
      info.wal_segment_index = 0;
      info.max_index_in_sort_window = 0;
      children_tablet_to_next_req_info.emplace_back(tablet_id, info);
    }

    RSTATUS_DCHECK(
        !tablet_id_to_table_id_map_[parent_tablet_id].empty(), NotFound,
        Format("Table_id not found for parent tablet_id $0"), parent_tablet_id);
    RSTATUS_DCHECK(
        tablet_next_req_map_.contains(parent_tablet_id), NotFound,
        Format("Next getchanges_request_info not found for parent tablet_id $0", parent_tablet_id));
    RSTATUS_DCHECK(
        tablet_queues_.contains(parent_tablet_id), NotFound,
        Format("Tablet queue not found for parent tablet_id $0", parent_tablet_id));

    // We cannot assert entry of parent tablet_id in last_sent_req_map because it is only
    // initialised after the 1st Getchanges call on a tablet. Therefore, in a scenario, it can
    // happen that on the 1st GetChanges call on the parent tablet, we might get the split error and
    // so, we might not even add an entry for the parent tablet in the last_sent_req_map.

    RETURN_NOT_OK(UpdateTabletMapsOnSplit(parent_tablet_id, children_tablet_to_next_req_info));
    return Status::OK();
  }

  RETURN_NOT_OK(ValidateTabletListCoverage(table_id, resp));

  for (const auto& tablet_checkpoint_pair : resp.tablet_checkpoint_pairs()) {
    auto tablet_id = tablet_checkpoint_pair.tablet_locations().tablet_id();
    TabletStreamInfo tablet_info = {.stream_id = stream_id_, .tablet_id = tablet_id};
    auto entry_opt = VERIFY_RESULT(cdc_service_->cdc_state_table_->TryFetchEntry(
        {tablet_id, stream_id_}, CDCStateTableEntrySelector().IncludeActiveTime()));
    RSTATUS_DCHECK(
        entry_opt && entry_opt->active_time.has_value(), NotFound,
        Format(
            "Unexpectedly could not find active time in the state table entry for tablet: $0, "
            "stream: $1",
            tablet_id, stream_id_));

    if (FLAGS_ysql_yb_enable_consistent_replication_from_hash_range && slot_hash_range_) {
      DCHECK(tablet_checkpoint_pair.has_tablet_locations());
      DCHECK(tablet_checkpoint_pair.tablet_locations().has_partition());
      if (!IsTabletEligibleForVWAL(
        tablet_id, tablet_checkpoint_pair.tablet_locations().partition())) {
          continue;
        }
    }

    // Skip adding the tablet to the polling list if it is expired / not-of-interest, as this will
    // render the slot useless.
    if (cdc_service_->CheckTabletExpiredOrNotOfInterest(tablet_info, *entry_opt->active_time)) {
      if (FLAGS_cdc_skip_unqualified_tables_for_polling) {
        LOG(WARNING) << "Tablet: " << tablet_id
                     << " is expired / not of interest for stream: " << stream_id_
                     << ". Will not add it to the VWAL's polling list.";
        continue;
      } else {
        return STATUS_FORMAT(
            IllegalState, Format(
                              "Cannot add tablet: $0 to the polling list as it has been "
                              "unqualified for stream: $1. To skip adding this tablet and proceed "
                              "enable the flag cdc_skip_unqualified_tables_for_polling.",
                              tablet_id, stream_id_));
      }
    }

    tablet_id_to_table_id_map_[tablet_id].insert(table_id);
    auto checkpoint = tablet_checkpoint_pair.cdc_sdk_checkpoint();
    if (!tablet_next_req_map_.contains(tablet_id)) {
      GetChangesRequestInfo info;
      info.from_op_id = OpId::FromPB(checkpoint);
      info.write_id = checkpoint.write_id();
      info.safe_hybrid_time = std::max(checkpoint.snapshot_time(), min_safe_hybrid_time);
      info.wal_segment_index = 0;
      info.max_index_in_sort_window = 0;
      tablet_next_req_map_[tablet_id] = info;
      VLOG_WITH_PREFIX(1) << "Adding entry in tablet_next_req map for tablet_id: " << tablet_id
                          << " table_id: " << table_id
                          << " with next getchanges_request_info: " << info.ToString();
    }

    if (!tablet_queues_.contains(tablet_id)) {
      tablet_queues_[tablet_id] = std::queue<std::shared_ptr<CDCSDKProtoRecordPB>>();
      VLOG_WITH_PREFIX(4) << "Adding empty tablet queue for tablet_id: " << tablet_id;
    }
  }

  return Status::OK();
}

Status CDCSDKVirtualWAL::UpdateTabletMapsOnSplit(
    const TabletId& parent_tablet_id,
    const std::vector<std::pair<TabletId, GetChangesRequestInfo>>
        children_tablet_to_next_req_info) {
  // First add children tablet entries in all relevant maps and initialise them with the values of
  // the parent tablet, then erase parent tablet's entry from these maps.
  const auto parent_tablet_table_id = tablet_id_to_table_id_map_.at(parent_tablet_id);
  const auto parent_next_req_info = tablet_next_req_map_.at(parent_tablet_id);

  LastSentGetChangesRequestInfo parent_last_sent_req_info;
  if (tablet_last_sent_req_map_.contains(parent_tablet_id)) {
    parent_last_sent_req_info = tablet_last_sent_req_map_.at(parent_tablet_id);
  } else {
    // If parent tablet's entry is not found in tablet_last_sent_req_map_, add children tablet
    // entries in this map with the same values that we are planning to send in the 1st GetChanges
    // call on the children tablets. It is safe to do this because without making the GetChanges
    // call on children tablets, we are not going to ship anything from the VWAL. Since, after the
    // 1st GetChanges call, this map will anyway be updated with the values present in the
    // tablet_next_req_map_, it is safe to perform the same step here itself.
    parent_last_sent_req_info.from_op_id = parent_next_req_info.from_op_id;
    parent_last_sent_req_info.safe_hybrid_time = parent_next_req_info.safe_hybrid_time;
  }

  for (const auto& [child_tablet_id, next_req_info] : children_tablet_to_next_req_info) {
    DCHECK(!tablet_id_to_table_id_map_.contains(child_tablet_id));
    tablet_id_to_table_id_map_[child_tablet_id] = parent_tablet_table_id;
    tablet_id_to_table_id_map_.erase(parent_tablet_id);

    DCHECK(!tablet_queues_.contains(child_tablet_id));
    tablet_queues_[child_tablet_id] = std::queue<std::shared_ptr<CDCSDKProtoRecordPB>>();
    VLOG_WITH_PREFIX(4) << "Adding empty tablet queue for child tablet_id: " << child_tablet_id;
    if (tablet_queues_.contains(parent_tablet_id)) {
      tablet_queues_.erase(parent_tablet_id);
      VLOG_WITH_PREFIX(4) << "Removed tablet queue for parent tablet_id: " << parent_tablet_id;
    }

    if (tablet_last_sent_req_map_.contains(parent_tablet_id)) {
      tablet_last_sent_req_map_.erase(parent_tablet_id);
      VLOG_WITH_PREFIX(4) << "Removed entry in tablet_last_sent_req_map_ for parent tablet_id: "
                          << parent_tablet_id;
    }

    DCHECK(!tablet_next_req_map_.contains(child_tablet_id));
    tablet_next_req_map_[child_tablet_id] = parent_next_req_info;
    if (next_req_info.from_op_id > parent_next_req_info.from_op_id) {
      tablet_next_req_map_[child_tablet_id].from_op_id = next_req_info.from_op_id;
    }
    if (next_req_info.safe_hybrid_time > parent_next_req_info.safe_hybrid_time) {
      tablet_next_req_map_[child_tablet_id].safe_hybrid_time = next_req_info.safe_hybrid_time;
    }
    VLOG_WITH_PREFIX(4) << "Added entry in tablet_next_req_map_ for child tablet_id: "
                        << child_tablet_id << " with next getchanges_request_info: "
                        << tablet_next_req_map_[child_tablet_id].ToString();
    if (tablet_next_req_map_.contains(parent_tablet_id)) {
      tablet_next_req_map_.erase(parent_tablet_id);
      VLOG_WITH_PREFIX(4) << "Removed entry in tablet_next_req_map_ for parent tablet_id: "
                          << parent_tablet_id;
    }
  }

  for (auto& entry : commit_meta_and_last_req_map_) {
    auto& last_req_map = entry.second.last_sent_req_for_begin_map;
    if (last_req_map.contains(parent_tablet_id)) {
      // Delete parent's tablet entry
      last_req_map.erase(parent_tablet_id);
      VLOG_WITH_PREFIX(4) << "Succesfully removed entry for parent tablet_id: " << parent_tablet_id
                          << "from last_sent_req_for_begin_map corresponding to commit_lsn: "
                          << entry.first;
    }
  }

  // Children resume from the parent's position, so they must keep skipping the same windows.
  if (auto windows_it = tablet_unpublished_windows_.find(parent_tablet_id);
      windows_it != tablet_unpublished_windows_.end()) {
    auto parent_windows = std::move(windows_it->second);
    tablet_unpublished_windows_.erase(windows_it);
    for (const auto& [child_tablet_id, _] : children_tablet_to_next_req_info) {
      tablet_unpublished_windows_[child_tablet_id] = parent_windows;
    }
  }

  LOG_WITH_PREFIX(INFO)
      << "Succesfully replaced parent tablet " << parent_tablet_id << " with children tablets "
      << children_tablet_to_next_req_info[0].first << " [next Getchanges req: "
      << tablet_next_req_map_[children_tablet_to_next_req_info[0].first].ToString() << "] & "
      << children_tablet_to_next_req_info[1].first << " [next Getchanges req: "
      << tablet_next_req_map_[children_tablet_to_next_req_info[1].first].ToString() << "]";

  return Status::OK();
}

Status CDCSDKVirtualWAL::InitLSNAndTxnIDGenerators(
    const CDCStateTableEntry& entry_opt) {
  RSTATUS_DCHECK_GT(
      *entry_opt.restart_lsn, 0, NotFound,
      Format(
          "Couldnt find restart_lsn on the slot's cdc_state entry for stream_id: $0", stream_id_));

  RSTATUS_DCHECK_GT(
      *entry_opt.confirmed_flush_lsn, 0, NotFound,
      Format(
          "Couldnt find confirmed_flush_lsn on the slot's cdc_state entry for stream_id: $0",
          stream_id_));

  RSTATUS_DCHECK_GT(
      *entry_opt.xmin, 0, NotFound,
      Format("Couldnt find xmin on the slot's cdc_state entry for stream_id: $0", stream_id_));

  RSTATUS_DCHECK_GT(
      *entry_opt.record_id_commit_time, 0, NotFound,
      Format(
          "Couldnt find unique record Id's commit_time on the slot's cdc_state entry for "
          "stream_id: $0",
          stream_id_));

  RSTATUS_DCHECK_GT(
      *entry_opt.last_pub_refresh_time, 0, NotFound,
      Format(
          "Couldnt find last_pub_refresh_time on the slot's cdc_state entry for stream_id: $0",
          stream_id_));

  last_seen_lsn_ = *entry_opt.restart_lsn;
  last_received_restart_lsn = *entry_opt.restart_lsn;
  last_received_confirmed_flush_lsn_ = *entry_opt.confirmed_flush_lsn;

  last_seen_txn_id_ = *entry_opt.xmin;

  last_pub_refresh_time = *entry_opt.last_pub_refresh_time;

  pub_refresh_times = ParsePubRefreshTimes(*entry_opt.pub_refresh_times);

  last_decided_pub_refresh_time =
      ParseLastDecidedPubRefreshTime(*entry_opt.last_decided_pub_refresh_time);

  last_persisted_record_id_commit_time_ = HybridTime(*entry_opt.record_id_commit_time);
  // Values from the slot's entry will be used to form a unique record ID corresponding to a COMMIT
  // record with commit_time set to the record_id_commit_time field of the state table.
  std::string commit_record_docdb_txn_id = "";
  TabletId commit_record_table_id = "";
  std::string commit_record_primary_key = "";
  last_seen_unique_record_id_ = std::make_shared<CDCSDKUniqueRecordID>(CDCSDKUniqueRecordID(
      false /* publication_refresh_record*/, RowMessage::COMMIT,
      last_persisted_record_id_commit_time_.ToUint64(), commit_record_docdb_txn_id,
      std::numeric_limits<uint64_t>::max(), std::numeric_limits<uint32_t>::max(),
      commit_record_table_id, commit_record_primary_key));

  last_shipped_commit.commit_lsn = last_seen_lsn_;
  last_shipped_commit.commit_txn_id = last_seen_txn_id_;
  last_shipped_commit.commit_record_unique_id = last_seen_unique_record_id_;
  last_shipped_commit.last_pub_refresh_time = last_pub_refresh_time;

  virtual_wal_safe_time_ = last_persisted_record_id_commit_time_;

  return Status::OK();
}

bool CanAddMoreRecords(uint64_t records_byte_size, int record_count) {
  if (FLAGS_cdc_use_byte_threshold_for_vwal_changes) {
    return records_byte_size < FLAGS_cdc_stream_records_threshold_size_bytes;
  }

  return record_count < static_cast<int>(FLAGS_cdcsdk_max_consistent_records);
}

Status CDCSDKVirtualWAL::GetConsistentChangesInternal(
    GetConsistentChangesResponsePB* resp, HostPort hostport, CoarseTimePoint deadline) {
  auto start_time = GetCurrentTimeMicros();
  MicrosecondsInt64 time_in_get_changes_micros = 0;

  std::unordered_set<TabletId> tablet_to_poll_list;
  // We will poll only a maximum of 'FLAGS_cdcsdk_vwal_tablets_to_poll_batch_size' empty tablet
  // queues. If there are more than that, then their ids will be stored in 'empty_tablet_queues'.
  std::vector<TabletId> empty_tablet_queues;
  std::vector<TabletId> empty_tablets_pending_drop;
  for (const auto& tablet_queue : tablet_queues_) {
    auto tablet_id = tablet_queue.first;
    auto records_queue = tablet_queue.second;

    if (IsPendingDropDrained(tablet_id)) {
      empty_tablets_pending_drop.push_back(tablet_id);
      continue;
    }
    if (records_queue.empty()) {
      if (tablet_id == kPublicationRefreshTabletID) {
        if (detect_publication_changes_implicitly_) {
          // Delete the empty pub refresh tablet queue, since it will be no longer used. Ideally we
          // will never reach here, since pub refresh queue is not created when
          // detect_publication_changes_implicitly_ is true.
          tablet_queues_.erase(kPublicationRefreshTabletID);
        } else {
          // Before shipping any LSN with commit time greater than the last_pub_refresh_time, we
          // need to persist the next pub_refresh_time.
          RETURN_NOT_OK(PushNextPublicationRefreshRecord());
        }
      } else {
        if (tablet_to_poll_list.size() < FLAGS_cdcsdk_vwal_tablets_to_poll_batch_size) {
          tablet_to_poll_list.insert(tablet_id);
        } else {
          empty_tablet_queues.push_back(tablet_id);
        }
      }
    }
  }
  for (const auto& tablet_id : empty_tablets_pending_drop) {
    EraseTabletPollingState(tablet_id);
  }
  if (!tablet_to_poll_list.empty()) {
    auto curr_time_micros = GetCurrentTimeMicros();
    RETURN_NOT_OK(GetChangesInternal(tablet_to_poll_list, hostport, deadline));
    time_in_get_changes_micros = GetCurrentTimeMicros() - curr_time_micros;
  }

  TabletRecordPriorityQueue sorted_records;
  // We will hold off on adding the records to the virtual WAL priority queue until we have polled
  // all the empty tablet queues. So once there is no tablet in 'empty_tablet_queues', we can add
  // the records from tablet_queues_ to the priority queue.
  if (empty_tablet_queues.empty()) {
    for (const auto& entry : tablet_queues_) {
      auto s = AddRecordToVirtualWalPriorityQueue(entry.first, &sorted_records);
      if (!s.ok()) {
        if (IsPendingDropDrained(entry.first)) {
          continue;
        }
        VLOG_WITH_PREFIX(1) << "Couldnt add entries to the VirtualWAL Queue for stream_id: "
                            << stream_id_ << " and tablet_id: " << entry.first;
        RETURN_NOT_OK(s.CloneAndReplaceCode(Status::Code::kTryAgain));
      }
    }
  }

  GetConsistentChangesRespMetadata metadata;
  uint64_t resp_records_size = 0;
  // We won't send any record in the response until we have polled all the empty tablet queues. So
  // once there is no tablet in 'empty_tablet_queues', we can start populating the records in the
  // response.
  while (CanAddMoreRecords(resp_records_size, resp->cdc_sdk_proto_records_size()) &&
         !sorted_records.empty() && empty_tablet_queues.empty()) {
    if (implicit_conversion_stop_time_.is_valid() &&
        !(is_txn_in_progress && curr_active_txn_commit_record) &&
        sorted_records.top().second.first->GetCommitTime() >
            implicit_conversion_stop_time_.ToUint64()) {
      // Every tablet queue has its next record in the priority queue, so every record committed up
      // to the stop time has been shipped, and the restart time can move to the stop time.
      virtual_wal_safe_time_ = std::max(virtual_wal_safe_time_, implicit_conversion_stop_time_);
      VLOG_WITH_PREFIX(2) << "Holding back records committed after the stop time "
                          << implicit_conversion_stop_time_;
      break;
    }
    auto tablet_record_info_pair = VERIFY_RESULT(
        GetNextRecordToBeShipped(&sorted_records, &empty_tablet_queues, hostport, deadline));
    const auto tablet_id = tablet_record_info_pair.first;
    const auto unique_id = tablet_record_info_pair.second.first;
    auto record = tablet_record_info_pair.second.second;

    if (tablet_id == master::kSysCatalogTabletId) {
      const auto pub_refresh_trigger =
          DeterminePubRefreshFromMasterRecord(tablet_record_info_pair.second);
      if (pub_refresh_trigger != PubRefreshTrigger::kNone) {
        const bool explicit_alter_pub_detected =
            pub_refresh_trigger == PubRefreshTrigger::kPublicationTableChanged ||
            pub_refresh_trigger == PubRefreshTrigger::kPublicationUpdated ||
            pub_refresh_trigger == PubRefreshTrigger::kPartitionHierarchyChanged;
        bool needs_table_list_refresh = true;
        last_pub_refresh_time = unique_id->GetCommitTime();
        if (FLAGS_ysql_yb_enable_replication_slot_transactional_ddl) {
          DCHECK(record->row_message().has_record_time());
          DCHECK(record->row_message().has_transaction_id());
          // We don't advance last_seen_unique_record_id_ for a table rewrite, since the rewritten
          // rows into the new DocDB table are written before the pg_class entry.
          if (pub_refresh_trigger != PubRefreshTrigger::kTableRewritten) {
            last_seen_unique_record_id_ = unique_id;
          }

          if (pub_refresh_trigger == PubRefreshTrigger::kPublicationUpdated) {
            // If the publication properties are updated, we don't need to refresh the table list.
            // For example: ALTER PUBLICATION SET (publish = 'insert');
            needs_table_list_refresh = false;
          } else if (pub_refresh_trigger != PubRefreshTrigger::kTableCreated) {
            resp->set_publication_refresh_record_time(record->row_message().record_time());
            resp->set_publication_refresh_txn_id(record->row_message().transaction_id());
          }
        }
        resp->set_needs_publication_table_list_refresh(needs_table_list_refresh);
        resp->set_publication_refresh_time(last_pub_refresh_time);
        resp->set_explicit_alter_publication_detected(explicit_alter_pub_detected);
        metadata.contains_publication_refresh_record = true;
        VLOG_WITH_PREFIX(1)
            << "Notifying walsender to refresh publication list in the GetConsistentChanges "
               "response at commit_time: "
            << last_pub_refresh_time
            << ", record_time: " << record->row_message().record_time()
            << ", needs_publication_table_list_refresh: " << needs_table_list_refresh
            << ", explicit_alter_publication_detected: " << explicit_alter_pub_detected;
        break;
      }
      // When detecting DDL from catalog DML, eligible pg_class/pg_attribute/pg_namespace records
      // fall through so they can be converted into synthetic DDL records below. A pg_namespace
      // record has no published table to check. We also allow BEGIN/COMMIT
      // from sys-catalog tables to fall through too otherwise in some cases, the synthetic DDL
      // record won't have a BEGIN/COMMIT if the txn didn't involve any user tablets.
      // For example: auto commit ALTER TABLE ADD COLUMN needs an enclosing BEGIN/COMMIT to be
      // sent to the walsender.
      if (!FLAGS_ysql_yb_enable_replication_slot_transactional_ddl ||
          !(record->row_message().op() == RowMessage_Op_BEGIN ||
            record->row_message().op() == RowMessage_Op_COMMIT ||
            (IsDmlOnPgCatalogTableForDetectingDDL(record) &&
             (record->row_message().table_id() == pg_namespace_table_id_ ||
              VERIFY_RESULT(GetPublishedTableIdFromPgCatalogRecord(record)))))) {
        continue;
      }
    }

    // We never ship safepoint record to the walsender.
    if (record->row_message().op() == RowMessage_Op_SAFEPOINT) {
      RETURN_NOT_OK(ValidateAndUpdateVWALSafeTime(*unique_id));
      continue;
    }

    // Skip generating LSN & txnID for a DDL record and directly add it to the response.
    if (record->row_message().op() == RowMessage_Op_DDL) {
      // When detecting DDL from catalog DML, discard the legacy CHANGE_METADATA_OP DDL records.
      // TODO(#30813): Skip sending the legacy DDL records from GetChanges.
      if (FLAGS_ysql_yb_enable_replication_slot_transactional_ddl) {
        VLOG_WITH_PREFIX(4) << "Discarding legacy DDL record: " << record->ShortDebugString();
        continue;
      }

      auto records = resp->add_cdc_sdk_proto_records();
      VLOG_WITH_PREFIX(1) << "Shipping DDL record: " << record->ShortDebugString();
      last_seen_ddl_commit_time_ = HybridTime(record->row_message().commit_time());
      records->CopyFrom(*record);
      metadata.ddl_records++;
      continue;
    }

    // We want to ship all the txns having same commit_time as a single txn. Therefore, when we
    // encounter the first commit_record for a txn in progress, dont ship it right away since
    // there can be more txns at the same commit_time that are not yet popped from PQ. We'll ship
    // the commit record for this pg_txn_id once we are sure that we have fully shipped all DMLs
    // with the same commit_time.
    if (record->row_message().op() == RowMessage_Op_COMMIT && !should_ship_commit) {
      // With transactional DDL, a publication refresh inside a DDL transaction can add a table
      // whose tablets return older transactions. Don't hold a COMMIT that can't get an LSN: it
      // would be picked to ship on every iteration and block the queue. It's rejected below with
      // the rest of its old transaction instead.
      if (is_txn_in_progress && !curr_active_txn_commit_record &&
          (!FLAGS_ysql_yb_enable_replication_slot_transactional_ddl ||
           unique_id->GreaterThanDistributedLSN(last_seen_unique_record_id_))) {
        VLOG_WITH_PREFIX(2) << "Encountered 1st commit record for txn_id: " << last_seen_txn_id_
                            << "with commit_time " << record->row_message().commit_time()
                            << ". Will store it for shipping later";
        curr_active_txn_commit_record =
            std::make_shared<TabletRecordInfoPair>(tablet_record_info_pair);
        continue;
      }

      // Discard any intermediate commit records having the same commit_time as the 1st commit
      // record we encountered.
      if (is_txn_in_progress && curr_active_txn_commit_record &&
          curr_active_txn_commit_record->second.second->row_message().commit_time() ==
              record->row_message().commit_time()) {
        VLOG_WITH_PREFIX(3)
            << "Encountered intermediate commit record with same commit_time for txn_id: "
            << last_seen_txn_id_ << ". Will skip it";
        continue;
      }
    }

    // When a publication refresh record is popped from the priority queue, stop populating further
    // records in the response. Set the fields 'needs_publication_table_list_refresh' and
    // 'publication_refresh_time' and return the response.
    // This is done only for the slots which have detect_publication_changes_implicitly_ set to
    // false. These are the slots that use pub refresh mechanism.
    if (unique_id->IsPublicationRefreshRecord() && !detect_publication_changes_implicitly_) {
      // The dummy transaction id is set in the publication refresh message only when the value of
      // the flag 'cdcsdk_enable_dynamic_table_support' is true. In other words, the VWAL notifies
      // the walsender to refresh publication when the pub refresh message has a dummy transaction
      // id.
      if (record->row_message().has_transaction_id() &&
          record->row_message().transaction_id() == kDummyTransactionID) {
        last_pub_refresh_time = unique_id->GetCommitTime();
        resp->set_needs_publication_table_list_refresh(true);
        resp->set_publication_refresh_time(last_pub_refresh_time);
        metadata.contains_publication_refresh_record = true;
        VLOG_WITH_PREFIX(1)
            << "Notifying walsender to refresh publication list in the GetConsistentChanges "
               "response at commit_time: "
            << last_pub_refresh_time;
        break;
      }
      continue;
    }

    auto row_message = record->mutable_row_message();
    auto lsn_result = GetRecordLSN(unique_id);
    auto txn_id_result = GetRecordTxnID(unique_id);

    if (!lsn_result.ok() || !txn_id_result.ok()) {
      VLOG_WITH_PREFIX(3) << "Couldnt generate LSN/txnID for record: "
                          << record->ShortDebugString();
      VLOG_WITH_PREFIX(3) << "Rejected record's unique_record_id: " << unique_id->ToString()
                          << ", Last_seen_unique_record_id: "
                          << last_seen_unique_record_id_->ToString()
                          << ", Rejected record received from tablet_id: " << tablet_id
                          << ", Last_shipped_record's tablet_id: " << last_shipped_record_tablet_id;
    }

    // Done before last_seen_unique_record_id_ moves to this record, and for the BEGIN records that
    // are not shipped because their transaction is merged with another one at the same commit time.
    MoveAbortedSubtxnsToResponse(row_message, resp);

    if (lsn_result.ok() && txn_id_result.ok()) {
      row_message->set_pg_lsn(*lsn_result);
      row_message->set_pg_transaction_id(*txn_id_result);
      last_seen_unique_record_id_ = unique_id;
      last_shipped_record_tablet_id = tablet_id;

      metadata.txn_ids.insert(row_message->pg_transaction_id());
      metadata.min_txn_id = std::min(metadata.min_txn_id, row_message->pg_transaction_id());
      metadata.max_txn_id = std::max(metadata.max_txn_id, row_message->pg_transaction_id());
      metadata.min_lsn = std::min(metadata.min_lsn, row_message->pg_lsn());
      metadata.max_lsn = std::max(metadata.max_lsn, row_message->pg_lsn());

      bool is_dml_on_pg_catalog_table = IsDmlOnPgCatalogTableForDetectingDDL(record);
      auto& record_entry = metadata.txn_id_to_ct_records_map_[*txn_id_result];
      switch (record->row_message().op()) {
        case RowMessage_Op_INSERT: {
          metadata.insert_records += is_dml_on_pg_catalog_table ? 0 : 1;
          record_entry.second += 1;
          record_entry.first = *lsn_result;
          break;
        }
        case RowMessage_Op_UPDATE: {
          metadata.update_records += is_dml_on_pg_catalog_table ? 0 : 1;
          record_entry.second += 1;
          record_entry.first = *lsn_result;
          break;
        }
        case RowMessage_Op_DELETE: {
          metadata.delete_records += is_dml_on_pg_catalog_table ? 0 : 1;
          record_entry.second += 1;
          record_entry.first = *lsn_result;
          break;
        }
        case RowMessage_Op_BEGIN: {
          RETURN_NOT_OK(AddEntryForBeginRecord({unique_id, record}));
          is_txn_in_progress = true;
          metadata.begin_records++;
          metadata.is_last_txn_fully_sent = false;
          break;
        }
        case RowMessage_Op_COMMIT: {
          last_shipped_commit.commit_lsn = *lsn_result;
          last_shipped_commit.commit_txn_id = *txn_id_result;
          last_shipped_commit.commit_record_unique_id = unique_id;
          last_shipped_commit.last_pub_refresh_time = last_pub_refresh_time;

          ResetCommitDecisionVariables();

          metadata.commit_records++;
          if (row_message->pg_transaction_id() == metadata.max_txn_id &&
              !metadata.is_last_txn_fully_sent) {
            metadata.is_last_txn_fully_sent = true;
          }
          RETURN_NOT_OK(ValidateAndUpdateVWALSafeTime(*unique_id));
          break;
        }

        case RowMessage_Op_DDL: FALLTHROUGH_INTENDED;
        case RowMessage_Op_TRUNCATE: FALLTHROUGH_INTENDED;
        case RowMessage_Op_READ: FALLTHROUGH_INTENDED;
        case RowMessage_Op_SAFEPOINT: FALLTHROUGH_INTENDED;
        case RowMessage_Op_UNKNOWN:
          break;
      }

      if (is_dml_on_pg_catalog_table) {
        RETURN_NOT_OK(AddSyntheticDDLRecordFromCatalogDML(
            record, resp, &metadata, &resp_records_size));
        continue;
      }

      VLOG_WITH_PREFIX(4) << "shipping record: " << record->ShortDebugString();

      auto records = resp->add_cdc_sdk_proto_records();
      resp_records_size += (*record).ByteSizeLong();
      records->CopyFrom(*record);
    }
  }

  auto s = UpdateRestartTimeIfRequired();
  if (!s.ok()) {
    LOG_WITH_PREFIX(WARNING) << "Could not update restart time for stream id: " << stream_id_
                 << ", because: " << s.ToString();
  }
  std::ostringstream oss;
  if (resp->cdc_sdk_proto_records_size() == 0) {
    oss.clear();
    oss << "Sending empty GetConsistentChanges response"
        << (empty_tablet_queues.empty()
                ? Format(" from total tablet queues: $0", tablet_queues_.size())
                : Format(" because $0 tablets are not polled yet", empty_tablet_queues.size()));
    YB_CDC_LOG_WITH_PREFIX_EVERY_N_SECS_OR_VLOG(oss, 300, 1);
  } else {
    MonoDelta vwal_lag;
    // VWAL lag is only calculated when the response contains a commit record. If there are
    // multiple commit records in the same resposne, lag will be calculated for the last shipped
    // commit.
    if (metadata.commit_records > 0) {
      auto current_clock_time_ht = HybridTime::FromMicros(GetCurrentTimeMicros());
      vwal_lag = current_clock_time_ht.PhysicalDiff(
          HybridTime::FromPB(last_shipped_commit.commit_record_unique_id->GetCommitTime()));
    }

    int64_t unacked_txn = 0;
    if (!commit_meta_and_last_req_map_.empty()) {
      unacked_txn = (metadata.max_txn_id -
            commit_meta_and_last_req_map_.begin()->second.record_metadata.commit_txn_id);
    }

    oss.clear();
    oss << "Sending non-empty GetConsistentChanges response from total tablet queues: "
        << tablet_queues_.size() << " with total_records: " << resp->cdc_sdk_proto_records_size()
        << ", resp size: " << resp_records_size << ", total_txns: " << metadata.txn_ids.size()
        << ", min_txn_id: "
        << ((metadata.min_txn_id == std::numeric_limits<uint32_t>::max()) ? 0 : metadata.min_txn_id)
        << ", max_txn_id: " << metadata.max_txn_id << ", min_lsn: "
        << (metadata.min_lsn == std::numeric_limits<uint64_t>::max() ? 0 : metadata.min_lsn)
        << ", max_lsn: " << metadata.max_lsn
        << ", is_last_txn_fully_sent: " << (metadata.is_last_txn_fully_sent ? "true" : "false")
        << ", begin_records: " << metadata.begin_records
        << ", commit_records: " << metadata.commit_records
        << ", insert_records: " << metadata.insert_records
        << ", update_records: " << metadata.update_records
        << ", delete_records: " << metadata.delete_records
        << ", ddl_records: " << metadata.ddl_records
        << ", contains_publication_refresh_record: " << metadata.contains_publication_refresh_record
        << ", VWAL lag: " << vwal_lag.ToPrettyString()
        << ", Number of unacked txns in VWAL: " << unacked_txn;

    YB_CDC_LOG_WITH_PREFIX_EVERY_N_SECS_OR_VLOG(oss, 300, 1);

    if (VLOG_IS_ON(3) && metadata.txn_ids.size() > 0) {
      std::ostringstream txn_oss;

      txn_oss << "Records per txn details:";

      for (const auto& entry : metadata.txn_id_to_ct_records_map_) {
        txn_oss << "{txn_id, ct, dml}: {" << entry.first << ", " << entry.second.first << ", "
                << entry.second.second << "} ";
      }

      VLOG_WITH_PREFIX(3) << (txn_oss).str();
    }
  }

  VLOG_WITH_PREFIX(1)
      << "Total time spent in processing GetConsistentChanges (GetConsistentChangesInternal) is: "
      << (GetCurrentTimeMicros() - start_time)
      << " microseconds, out of which the time spent in GetChangesInternal is: "
      << time_in_get_changes_micros << " microseconds.";

  return Status::OK();
}

bool IsRetryableError(const Status& status) {
  DCHECK(!status.ok()) << "Status is not expected to be OK when calling IsRetryableError, "
                       << "status: " << status.ToString();

  for (const auto& pattern : CDCSDKVirtualWAL::kRetryableErrorPatterns) {
    if (status.code() == pattern.first &&
        status.message().ToBuffer().find(pattern.second) != std::string::npos) {
      return true;
    }
  }

  return false;
}

Status CDCSDKVirtualWAL::GetChangesInternal(
    const std::unordered_set<TabletId> tablet_to_poll_list, HostPort hostport,
    CoarseTimePoint deadline) {
  VLOG_WITH_PREFIX(2) << "Tablet poll list has " << tablet_to_poll_list.size()
                      << " tablets : " << AsString(tablet_to_poll_list);
  for (const auto& tablet_id : tablet_to_poll_list) {
    GetChangesRequestPB req;
    GetChangesResponsePB resp;

    RETURN_NOT_OK(PopulateGetChangesRequest(tablet_id, &req));

    auto cdc_proxy = GetCDCServiceProxy(hostport);
    rpc::RpcController rpc;
    rpc.set_deadline(deadline);
    auto s = cdc_proxy->GetChanges(req, &resp, &rpc);
    std::string error_msg = Format("Error calling GetChanges on tablet_id: $0", tablet_id);
    if (!s.ok()) {
      LOG_WITH_PREFIX(WARNING) << "GetChanges failed for tablet_id: " << tablet_id
                               << " with error: " << s.CloneAndPrepend(error_msg).ToString();
      RETURN_NOT_OK(s);
    } else {
      if (resp.has_error()) {
        s = StatusFromPB(resp.error().status());
        if (s.IsTabletSplit()) {
          RSTATUS_DCHECK(
              tablet_id_to_table_id_map_.contains(tablet_id), InternalError,
              Format("Couldnt find the correspondig table_id for tablet_id: $0", tablet_id));
          LOG_WITH_PREFIX(INFO) << "Tablet split encountered on tablet_id : " << tablet_id
                                << " on table_id: "
                                << *tablet_id_to_table_id_map_[tablet_id].begin()
                                << ". Fetching children tablets";

          // It is safe to get the table_id at the begin position since there will be only one
          // single entry in the set unless it's a colocated table case, in which case, the tablet
          // is not expected to split.
          RSTATUS_DCHECK(
              tablet_id_to_table_id_map_[tablet_id].size() == 1, InternalError,
              "More than one table found to be residing on a split tablet");
          s = GetTabletListAndCheckpoint(
              *tablet_id_to_table_id_map_[tablet_id].begin(), hostport, deadline, tablet_id);
          if (!s.ok()) {
            error_msg = Format("Error fetching children tablets for tablet_id: $0", tablet_id);
            LOG_WITH_PREFIX(WARNING) << s.CloneAndPrepend(error_msg).ToString();
            RETURN_NOT_OK(s);
          }
          continue;
        } else {
          // Replace the status code with 'kTryAgain' for the errors which are retryable so they
          // don't get propagated to walsender.
          if (IsRetryableError(s)) {
            s = s.CloneAndReplaceCode(Status::Code::kTryAgain);
          }
          LOG_WITH_PREFIX(WARNING) << "GetChanges failed for tablet_id: " << tablet_id
                                   << " with error: " << s.CloneAndPrepend(error_msg).ToString();
          RETURN_NOT_OK(s);
        }
      }
    }

    RETURN_NOT_OK(AddRecordsToTabletQueue(tablet_id, &resp));
    RETURN_NOT_OK(UpdateTabletCheckpointForNextRequest(tablet_id, &resp));

    if (PREDICT_FALSE(FLAGS_TEST_cdcsdk_vwal_getchanges_rpc_delay_ms > 0)) {
      SleepFor(MonoDelta::FromMilliseconds(FLAGS_TEST_cdcsdk_vwal_getchanges_rpc_delay_ms));
    }
  }

  return Status::OK();
}

Status CDCSDKVirtualWAL::PopulateGetChangesRequest(
    const TabletId& tablet_id, GetChangesRequestPB* req) {
  RSTATUS_DCHECK(
      tablet_next_req_map_.contains(tablet_id), InternalError,
      Format("Couldn't find entry in the tablet checkpoint map for tablet_id: $0", tablet_id));
  const GetChangesRequestInfo& next_req_info = tablet_next_req_map_[tablet_id];
  req->set_stream_id(stream_id_.ToString());
  // Make the CDC service return the values as QLValuePB.
  req->set_cdcsdk_request_source(CDCSDKRequestSource::WALSENDER);
  req->set_tablet_id(tablet_id);
  req->set_getchanges_resp_max_size_bytes(FLAGS_cdcsdk_vwal_getchanges_resp_max_size_bytes);
  // It is safe to set the safe_hybrid_time as the max of the next_req_info's safe_hybrid_time
  // and last_persisted_record_id_commit_time_ because upon restart VWAL will always send records
  // with commit time greater than restart time. When we have successive GetChanges calls (i.e VWAL
  // running in steady state), next_req_info.safe_hybrid_time will always be >= restart_time.
  req->set_safe_hybrid_time(
      std::max(next_req_info.safe_hybrid_time, last_persisted_record_id_commit_time_.ToUint64()));
  req->set_wal_segment_index(next_req_info.wal_segment_index);
  req->set_max_index_in_sort_window(next_req_info.max_index_in_sort_window);

  // We dont set the snapshot_time in from_cdc_sdk_checkpoint object of GetChanges request since it
  // is not used by the GetChanges RPC.
  auto req_checkpoint = req->mutable_from_cdc_sdk_checkpoint();
  req_checkpoint->set_term(next_req_info.from_op_id.term);
  req_checkpoint->set_index(next_req_info.from_op_id.index);
  req_checkpoint->set_key(next_req_info.key);
  req_checkpoint->set_write_id(next_req_info.write_id);

  if (!ShouldPopulateExplicitCheckpoint()) {
    VLOG_WITH_PREFIX(1) << "Will not be populating the explicit checkpoint with GetChanges "
                        << "request since we have unacknowledged DDL(s). Sending request as "
                        << req->ShortDebugString();
    return Status::OK();
  }

  if (!commit_meta_and_last_req_map_.empty()) {
    const auto& last_sent_req_for_begin_map =
        commit_meta_and_last_req_map_.begin()->second.last_sent_req_for_begin_map;
    if (last_sent_req_for_begin_map.contains(tablet_id)) {
      const LastSentGetChangesRequestInfo& last_sent_req_info =
          last_sent_req_for_begin_map.at(tablet_id);
      auto explicit_checkpoint = req->mutable_explicit_cdc_sdk_checkpoint();
      explicit_checkpoint->set_term(last_sent_req_info.from_op_id.term);
      explicit_checkpoint->set_index(last_sent_req_info.from_op_id.index);
      explicit_checkpoint->set_snapshot_time(last_sent_req_info.safe_hybrid_time);
    } else {
      // One possible scenario where we may not find last_sent_from_op_id for a tablet is in case
      // of children tablets after a tablet split. Consider this scenario: We shipped a BEGIN
      // record from Parent tablet P1. At this moment, we'll add an entry for the begin record
      // into the begin_record_consumption_info map and it will contain last_sent_from_op_id of
      // P1. Now, suppose P1 was polled and we received a split error. We'll get the children
      // tablet C1 & C2 and we'll poll on C1 & C2 in the same GetConsistentChanges call. Suppose,
      // after this, we received an UpdateRestartLSN RPC call for a record that was part of the
      // txn shipped from P1. Now, in the next GetChanges call on C1 & C2, we wont find
      // last_sent_from_op_id on C1 & C2. Note that we havent shipped any new txns from C1/C2, so
      // the begin_record_consumption_info map still holds the begin record shipped from P1.
      // TODO (20968): We should send parent's last sent explicit checkpoint on the 1st call on
      // children tablets to release resources.
      LOG_WITH_PREFIX(INFO) << "Couldnt find last_sent_from_op_id for tablet_id: " << tablet_id;
    }
  } else {
    // Send the from_checkpoint as the explicit checkpoint.
    auto explicit_checkpoint = req->mutable_explicit_cdc_sdk_checkpoint();
    explicit_checkpoint->set_term(next_req_info.from_op_id.term);
    explicit_checkpoint->set_index(next_req_info.from_op_id.index);
    explicit_checkpoint->set_snapshot_time(next_req_info.safe_hybrid_time);
  }

  VLOG_WITH_PREFIX(2) << "Populated GetChanges Request: " << req->ShortDebugString();

  return Status::OK();
}

Status CDCSDKVirtualWAL::AddRecordsToTabletQueue(
    const TabletId& tablet_id, const GetChangesResponsePB* resp) {
  RSTATUS_DCHECK(
      tablet_queues_.contains(tablet_id), InternalError,
      Format("Couldn't find tablet queue for tablet_id: $0", tablet_id));
  std::queue<std::shared_ptr<CDCSDKProtoRecordPB>>& tablet_queue = tablet_queues_[tablet_id];
  if (resp->cdc_sdk_proto_records_size() > 0) {
    for (const auto& record : resp->cdc_sdk_proto_records()) {
      // cdc_service sends artificially generated DDL records whenever it has a cache miss while
      // checking for table schema. These DDL records do not have a commit_time value as they does
      // not correspond to an actual WAL entry. Hence, it is safe to skip them from adding into the
      // tablet queue.
      if (record.row_message().has_commit_time()) {
        auto queued_record = std::make_shared<CDCSDKProtoRecordPB>(record);
        const auto op = record.row_message().op();
        if (PREDICT_FALSE(FLAGS_TEST_cdcsdk_vwal_round_up_commit_time_usec > 0) &&
            tablet_id != master::kSysCatalogTabletId &&
            (op == RowMessage_Op_BEGIN || op == RowMessage_Op_COMMIT ||
             op == RowMessage_Op_INSERT || op == RowMessage_Op_UPDATE ||
             op == RowMessage_Op_DELETE)) {
          // Rounding up, not down, keeps a commit time at or above the virtual WAL safe
          // time already reached, below which records are dropped.
          const uint64_t unit = HybridTime::FromMicros(
              FLAGS_TEST_cdcsdk_vwal_round_up_commit_time_usec).ToUint64();
          const uint64_t commit_time = record.row_message().commit_time();
          queued_record->mutable_row_message()->set_commit_time(
              (commit_time + unit - 1) / unit * unit);
        }
        tablet_queue.push(std::move(queued_record));
      } else {
        DCHECK_EQ(record.row_message().op(), RowMessage_Op_DDL);
        VLOG_WITH_PREFIX(3) << "Filtered record due to lack of commit_time: "
                            << record.ShortDebugString();
      }
    }
  }

  return Status::OK();
}

// We do not assign LSNs to DDL records. As a result we can only infer the acknowledgement of the
// RELATION messages based on the acknowledgement of subsequent DMLs. Upon encountering DDLs, we
// stop sending explicit checkpoint in the GetChanges requests until the restart time crosses the
// last seen DDL's commit time, hence signifying its acknowledgement.
bool CDCSDKVirtualWAL::ShouldPopulateExplicitCheckpoint() {
  return !last_seen_ddl_commit_time_.is_valid() ||
         (last_persisted_record_id_commit_time_ > last_seen_ddl_commit_time_);
}

Status CDCSDKVirtualWAL::UpdateTabletCheckpointForNextRequest(
    const TabletId& tablet_id, const GetChangesResponsePB* resp) {
  RSTATUS_DCHECK(
      tablet_next_req_map_.contains(tablet_id), InternalError,
      Format("Couldn't find entry in the tablet checkpoint map for tablet_id: $0", tablet_id));

  // Update the tablet_last_sent_req_map_ with the current GetChanges request info so that it can be
  // used as the explicit checkpoint in the next GetChanges call.
  const GetChangesRequestInfo& request_info = tablet_next_req_map_[tablet_id];
  LastSentGetChangesRequestInfo info;
  info.from_op_id = request_info.from_op_id;
  info.safe_hybrid_time = request_info.safe_hybrid_time;
  tablet_last_sent_req_map_[tablet_id] = info;

  // Update the tablet_next_req_map_ with the response checkpoint of the current GetChanges call.
  GetChangesRequestInfo& tablet_checkpoint_info = tablet_next_req_map_[tablet_id];
  tablet_checkpoint_info.from_op_id = OpId::FromPB(resp->cdc_sdk_checkpoint());
  tablet_checkpoint_info.key = resp->cdc_sdk_checkpoint().key();
  tablet_checkpoint_info.write_id = resp->cdc_sdk_checkpoint().write_id();
  tablet_checkpoint_info.safe_hybrid_time = resp->safe_hybrid_time();
  tablet_checkpoint_info.wal_segment_index = resp->wal_segment_index();
  tablet_checkpoint_info.max_index_in_sort_window = resp->max_index_in_sort_window();

  return Status::OK();
}

Status CDCSDKVirtualWAL::AddRecordToVirtualWalPriorityQueue(
    const TabletId& tablet_id, TabletRecordPriorityQueue* sorted_records) {
  auto tablet_queue = &tablet_queues_[tablet_id];
  while (true) {
    if (tablet_queue->empty()) {
      return STATUS_FORMAT(
          InternalError, Format("Tablet queue is empty for tablet_id: $0", tablet_id));
    }
    auto record = tablet_queue->front();
    bool is_publication_refresh_record =
        tablet_id == kPublicationRefreshTabletID ||
        (!FLAGS_ysql_yb_enable_replication_slot_transactional_ddl &&
         tablet_id == master::kSysCatalogTabletId);
    bool result =
        CDCSDKUniqueRecordID::CanFormUniqueRecordId(is_publication_refresh_record, record);
    if (result) {
      auto unique_id = std::make_shared<CDCSDKUniqueRecordID>(
          CDCSDKUniqueRecordID(is_publication_refresh_record, record));

      if (FLAGS_cdcsdk_update_restart_time_when_nothing_to_stream &&
          virtual_wal_safe_time_.is_valid() &&
          unique_id->GetCommitTime() < virtual_wal_safe_time_.ToUint64()) {
        VLOG_WITH_PREFIX(3) << "Received a record with commit time lesser than virtual wal "
                               "safe time. The unique id for filtered record: "
                            << unique_id->ToString()
                            << " . virtual_wal_safe_time_: " << virtual_wal_safe_time_.ToUint64()
                            << ". The filtered record is: " << record->ShortDebugString();
        tablet_queue->pop();
        continue;
      }

      if (SkipRecordInUnpublishedWindow(tablet_id, unique_id->GetCommitTime())) {
        VLOG_WITH_PREFIX(3) << "Skipping record committed while its table was out of the "
                            << "publication, tablet_id: " << tablet_id
                            << ". The unique id for filtered record: " << unique_id->ToString();
        tablet_queue->pop();
        continue;
      }

      // Parked tablet: hold records past the cutoff in the queue instead of discarding them, in
      // case the tablet is re-added before it is erased.
      auto cutoff_it = tablets_pending_drop_from_poll_.find(tablet_id);
      if (cutoff_it != tablets_pending_drop_from_poll_.end() &&
          unique_id->GetCommitTime() > cutoff_it->second) {
        return STATUS_FORMAT(
            InternalError, "Tablet $0 is pending drop and has no records up to its cutoff $1",
            tablet_id, cutoff_it->second);
      }

      sorted_records->push({tablet_id, {unique_id, record}});
      break;
    } else {
      DLOG(FATAL) << "Received unexpected record from Tablet Queue: " << record->DebugString();
      tablet_queue->pop();
    }
  }
  return Status::OK();
}

Result<TabletRecordInfoPair> CDCSDKVirtualWAL::GetNextRecordToBeShipped(
    TabletRecordPriorityQueue* sorted_records, std::vector<TabletId>* empty_tablet_queues,
    const HostPort hostport, const CoarseTimePoint deadline) {
  TabletRecordInfoPair tablet_record_info_pair;
  if (is_txn_in_progress && curr_active_txn_commit_record) {
    // If we have already encounterd a commit record for the current txn_in_progress,
    // curr_active_txn_commit_record will point to a valid commit record. At this point, peek the
    // next entry of PQ and check if the curr_active_txn_commit_record's unique ID is less than the
    // peeked entry's unique record ID by calling CanGenerateLSN().
    //
    // If peeked entry's unique record ID > curr_active_txn_commit_record's unique ID,
    // this implies that we have shipped all the DMLs with the same commit_time, therefore, we can
    // now ship the commit record for the current pg_txn_id. So, skip popping a record from the PQ
    // in this case and pass the commit record to the LSN generator.
    auto next_pq_entry = sorted_records->top();
    auto next_record_unique_id = next_pq_entry.second.first;
    auto commit_record_unique_id = curr_active_txn_commit_record->second.first;
    if (next_record_unique_id->GreaterThanDistributedLSN(commit_record_unique_id)) {
      VLOG_WITH_PREFIX(2)
          << "Can generate LSN for commit record. Will ship the commit record for txn_id: "
          << last_seen_txn_id_;
      should_ship_commit = true;
      tablet_record_info_pair = *curr_active_txn_commit_record;
    } else {
      VLOG_WITH_PREFIX(3) << "Cannot generate LSN for commit record of txn_id: "
                          << last_seen_txn_id_ << ". Will pop from PQ";
      tablet_record_info_pair = VERIFY_RESULT(
          FindConsistentRecord(sorted_records, empty_tablet_queues, hostport, deadline));
    }
  } else {
    tablet_record_info_pair = VERIFY_RESULT(
        FindConsistentRecord(sorted_records, empty_tablet_queues, hostport, deadline));
  }

  return tablet_record_info_pair;
}

Result<TabletRecordInfoPair> CDCSDKVirtualWAL::FindConsistentRecord(
    TabletRecordPriorityQueue* sorted_records, std::vector<TabletId>* empty_tablet_queues,
    const HostPort hostport, const CoarseTimePoint deadline) {
  auto tablet_record_info_pair = sorted_records->top();
  auto tablet_id = tablet_record_info_pair.first;
  sorted_records->pop();
  tablet_queues_[tablet_id].pop();

  // Add next record from the tablet queue if available.
  auto s = AddRecordToVirtualWalPriorityQueue(tablet_id, sorted_records);
  if (!s.ok()) {
    if (IsPendingDropDrained(tablet_id)) {
      return tablet_record_info_pair;
    }
    empty_tablet_queues->push_back(tablet_id);
  }

  return tablet_record_info_pair;
}

Status CDCSDKVirtualWAL::ValidateAndUpdateVWALSafeTime(const CDCSDKUniqueRecordID& popped_record) {
  if (!FLAGS_cdcsdk_update_restart_time_when_nothing_to_stream) {
    return Status::OK();
  }

  if (popped_record.GetOp() != RowMessage_Op_COMMIT &&
      popped_record.GetOp() != RowMessage_Op_SAFEPOINT) {
    return Status::OK();
  }

  DCHECK(virtual_wal_safe_time_.is_valid());
  // The virtual wal safe time should be non decreasing. We allow the popped record's commit time to
  // be equal to virtual_wal_safe_time_ here because there can be multiple commit / safepoint
  // records with same commit time in the priority queue. Ideally we should never get a record which
  // fails this check since we filter while inserting to the priority queue.
  RSTATUS_DCHECK(
      popped_record.GetCommitTime() >= virtual_wal_safe_time_.ToUint64(), IllegalState,
      "Received a record with commit time: $0 lesser than the Virtual WAL safe "
      "time: $1. This record will not be shipped, filtered record: $2",
      popped_record.GetCommitTime(), virtual_wal_safe_time_.ToUint64(), popped_record.ToString());

  virtual_wal_safe_time_ = HybridTime(popped_record.GetCommitTime());
  return Status::OK();
}

Status CDCSDKVirtualWAL::UpdateRestartTimeIfRequired() {
  if (!FLAGS_cdcsdk_update_restart_time_when_nothing_to_stream) {
    return Status::OK();
  }

  auto current_time = HybridTime::FromMicros(GetCurrentTimeMicros());
  if (last_restart_lsn_read_time_.is_valid() &&
      current_time.PhysicalDiff(last_restart_lsn_read_time_) <
          MonoDelta::FromSeconds(FLAGS_cdcsdk_update_restart_time_interval_secs)) {
    return Status::OK();
  }

  last_restart_lsn_read_time_ = current_time;

  if (last_received_restart_lsn >= last_seen_lsn_) {
    RETURN_NOT_OK(UpdateAndPersistLSNInternal(
        last_received_confirmed_flush_lsn_, last_received_restart_lsn,
        true /* use_vwal_safe_time */));
  }

  return Status::OK();
}

Result<uint64_t> CDCSDKVirtualWAL::GetRecordLSN(
    const std::shared_ptr<CDCSDKUniqueRecordID>& curr_unique_record_id) {
  // We want to stream all records with the same commit_time as a single transaction even if the
  // changes were done as part of separate transactions. This check helps to filter
  // duplicate records like BEGIN/COMMIT that can be received in case of multi-shard transaction or
  // multiple transactions with same commit_time.
  if (curr_unique_record_id->GreaterThanDistributedLSN(last_seen_unique_record_id_)) {
    switch (slot_lsn_type_) {
      case ReplicationSlotLsnType_SEQUENCE:
        last_seen_lsn_ += 1;
        break;
      case ReplicationSlotLsnType_HYBRID_TIME:
        last_seen_lsn_ = curr_unique_record_id->GetCommitTime();
        break;
      default:
        return STATUS_FORMAT(
            IllegalState,
            Format("Invalid LSN type specified $0 for stream $1", slot_lsn_type_, stream_id_));
    }

    return last_seen_lsn_;
  }

  return STATUS_FORMAT(InternalError, "RecordID is less than or equal to last seen RecordID");
}

Result<uint32_t> CDCSDKVirtualWAL::GetRecordTxnID(
    const std::shared_ptr<CDCSDKUniqueRecordID>& curr_unique_record_id) {
  auto last_seen_commit_time = last_seen_unique_record_id_->GetCommitTime();
  auto curr_record_commit_time = curr_unique_record_id->GetCommitTime();

  if (last_seen_commit_time < curr_record_commit_time) {
    last_seen_txn_id_ += 1;
    return last_seen_txn_id_;
  } else if (last_seen_commit_time == curr_record_commit_time) {
    return last_seen_txn_id_;
  }

  return STATUS_FORMAT(InternalError, "Record's commit_time is lesser than last seen record.");
}

void CDCSDKVirtualWAL::MoveAbortedSubtxnsToResponse(
    RowMessage* row_message, GetConsistentChangesResponsePB* resp) {
  // A BEGIN at an earlier commit time is a duplicate of one already handled.
  if (!FLAGS_ysql_yb_enable_replication_slot_transactional_ddl ||
      row_message->op() != RowMessage_Op_BEGIN || !row_message->has_aborted_subtxns() ||
      row_message->commit_time() < last_seen_unique_record_id_->GetCommitTime()) {
    return;
  }

  auto& entry = (*resp->mutable_aborted_subtxns())[row_message->transaction_id()];
  entry.set_commit_time(row_message->commit_time());
  *entry.mutable_aborted_subtxns() = std::move(*row_message->mutable_aborted_subtxns());
  row_message->clear_aborted_subtxns();
}

Status CDCSDKVirtualWAL::AddEntryForBeginRecord(const RecordInfo& record_info) {
  auto commit_lsn = last_shipped_commit.commit_lsn;
  CommitMetadataAndLastSentRequest obj;
  obj.record_metadata = last_shipped_commit;
  obj.last_sent_req_for_begin_map =
      std::unordered_map<TabletId, LastSentGetChangesRequestInfo>(tablet_last_sent_req_map_);
  DCHECK(commit_meta_and_last_req_map_.find(commit_lsn) == commit_meta_and_last_req_map_.end());
  commit_meta_and_last_req_map_[commit_lsn] = obj;
  VLOG_WITH_PREFIX(2) << "Popped BEGIN record, adding an entry in commit_meta_map with commit_lsn: "
                      << commit_lsn << ", txn_id: " << last_shipped_commit.commit_txn_id
                      << ", commit_time: "
                      << last_shipped_commit.commit_record_unique_id->GetCommitTime();

  return Status::OK();
}

Result<uint64_t> CDCSDKVirtualWAL::UpdateAndPersistLSNInternal(
    const uint64_t confirmed_flush_lsn, const uint64_t restart_lsn_hint,
    const bool use_vwal_safe_time) {
  if (restart_lsn_hint < last_received_restart_lsn) {
    return STATUS_FORMAT(
        IllegalState, Format(
                          "Received restart LSN $0 is less than the last received restart LSN $1",
                          restart_lsn_hint, last_received_restart_lsn));
  }

  CommitRecordMetadata record_metadata = last_shipped_commit;
  if (restart_lsn_hint < last_shipped_commit.commit_lsn) {
    RSTATUS_DCHECK(
        !use_vwal_safe_time, IllegalState,
        "When trying to move the restart time to VWAL safe time we should always have restart_lsn "
        "equal to the last_seen_lsn.");
    RETURN_NOT_OK(TruncateMetaMap(restart_lsn_hint));
    record_metadata = commit_meta_and_last_req_map_.begin()->second.record_metadata;
    VLOG_WITH_PREFIX(2) << "Restart_lsn " << restart_lsn_hint
                        << " is less than last_shipped_commit lsn "
                        << last_shipped_commit.commit_lsn;
  } else {
    // Special case: restart_lsn >= last_shipped_commit.commit_lsn
    // Remove all entries < last_shipped_commit.commit_lsn. Incase the map becomes empty, we send
    // the from_cdc_sdk_checkpoint as the explicit checkpoint on the next GetChanges on all of the
    // empty tablet queues.
    VLOG_WITH_PREFIX(2) << "Restart_lsn " << restart_lsn_hint
                        << " is greater than equal to last_shipped_commit lsn "
                        << last_shipped_commit.commit_lsn;
    auto pos = commit_meta_and_last_req_map_.lower_bound(last_shipped_commit.commit_lsn);
    commit_meta_and_last_req_map_.erase(commit_meta_and_last_req_map_.begin(), pos);
  }

  auto pub_refresh_trim_time = use_vwal_safe_time ? virtual_wal_safe_time_.ToUint64()
                                                  : record_metadata.last_pub_refresh_time;

  // Find the last pub_refresh_time that will be trimmed, i.e. the entry in pub_refresh_times with
  // largest value that is <= pub_refresh_trim_time.
  auto itr = pub_refresh_times.upper_bound(pub_refresh_trim_time);
  uint64_t last_trimmed_pub_refresh_time = 0;
  if (itr != pub_refresh_times.begin()) {
    last_trimmed_pub_refresh_time = *(--itr);
  }

  // Remove the entries from pub_refresh_times which are <= pub_refresh_trim_time.
  pub_refresh_times.erase(
      pub_refresh_times.begin(), pub_refresh_times.upper_bound(pub_refresh_trim_time));

  RETURN_NOT_OK(UpdateSlotEntryInCDCState(
      confirmed_flush_lsn, record_metadata, use_vwal_safe_time, last_trimmed_pub_refresh_time));
  last_received_restart_lsn = restart_lsn_hint;
  last_received_confirmed_flush_lsn_ = confirmed_flush_lsn;

  return record_metadata.commit_lsn;
}

xrepl::StreamId CDCSDKVirtualWAL::GetStreamId() {
  return stream_id_;
}

Status CDCSDKVirtualWAL::TruncateMetaMap(const uint64_t restart_lsn) {
  RSTATUS_DCHECK_LT(
      restart_lsn, last_shipped_commit.commit_lsn, InvalidArgument,
      "Restart lsn should be less than last shipped commit lsn");
  // Get the first entry whose commit_lsn > restart_lsn.
  auto itr = commit_meta_and_last_req_map_.upper_bound(restart_lsn);

  // There should definitely exist atleast one entry in the map whose commit_lsn < restart_lsn.
  // Therefore itr should never point the begin entry of the map. Consider the following for
  // correctness: Let T be the earliest unacked txn. Say T= txnid 100. This means that T=99 has been
  // acked in the past. Otherwise, T=99 would have been the earliest unacked txn. The fact that T=99
  // has been acked implies that last_received_restart_lsn >= c99 Therefore, now, we have c99 as the
  // 1st entry (begin) of the map. Therefor, restart_lsn will always be >= c99 and
  // Upper_bound(c99)will always return itr > map.begin().
  RSTATUS_DCHECK(
      itr != commit_meta_and_last_req_map_.begin(), NotFound,
      "Couldn't find any entry whose commit_lsn < restart_lsn");

  // Decrement by 1 to get the greatest entry whose commit_lsn is < restart_lsn. Invariant is <
  // and not <= because the restart_lsn passed to this method will always be equal to some
  // commit_lsn + 1.
  --itr;

  // Erase all entries in the map starting from the [start, itr).
  commit_meta_and_last_req_map_.erase(commit_meta_and_last_req_map_.begin(), itr);

  return Status::OK();
}

Status CDCSDKVirtualWAL::UpdateSlotEntryInCDCState(
    const uint64_t confirmed_flush_lsn, const CommitRecordMetadata& record_metadata,
    const bool use_vwal_safe_time, const uint64_t last_trimmed_pub_refresh_time) {
  CDCStateTableEntry entry(kCDCSDKSlotEntryTabletId, stream_id_);
  entry.confirmed_flush_lsn = confirmed_flush_lsn;
  // Also update the return value sent from UpdateAndPersistLSNInternal if the restart_lsn value is
  // changed here.
  entry.restart_lsn = record_metadata.commit_lsn;
  entry.xmin = record_metadata.commit_txn_id;
  entry.record_id_commit_time = use_vwal_safe_time
                                    ? virtual_wal_safe_time_.ToUint64()
                                    : record_metadata.commit_record_unique_id->GetCommitTime();
  entry.cdc_sdk_safe_time = entry.record_id_commit_time;
  entry.last_pub_refresh_time = (use_vwal_safe_time && last_trimmed_pub_refresh_time > 0)
                                    ? last_trimmed_pub_refresh_time
                                    : record_metadata.last_pub_refresh_time;
  entry.pub_refresh_times = GetPubRefreshTimesString();
  // Doing an update instead of upsert since we expect an entry for the slot to already exist in
  // cdc_state.
  std::ostringstream oss;
  oss << "Updating slot entry in cdc_state with confirmed_flush_lsn: " << confirmed_flush_lsn
      << ", restart_lsn: " << record_metadata.commit_lsn
      << ", xmin: " << record_metadata.commit_txn_id
      << ", commit_time: " << record_metadata.commit_record_unique_id->GetCommitTime()
      << ", last_pub_refresh_time: " << record_metadata.last_pub_refresh_time
      << ", pub_refresh_times: " << GetPubRefreshTimesString();
  YB_CDC_LOG_WITH_PREFIX_EVERY_N_SECS_OR_VLOG(oss, 300, 1);

  RETURN_NOT_OK(cdc_service_->cdc_state_table_->UpdateEntries({entry}));

  // Update the local copy of slot restart time after successfully updating the cdc_state entry.
  last_persisted_record_id_commit_time_ = HybridTime(*entry.record_id_commit_time);

  return Status::OK();
}

Status CDCSDKVirtualWAL::UpdatePubRefreshInfoInCDCState(bool update_pub_refresh_times) {
  CDCStateTableEntry entry(kCDCSDKSlotEntryTabletId, stream_id_);
  if (update_pub_refresh_times) {
    entry.pub_refresh_times = GetPubRefreshTimesString();
    VLOG_WITH_PREFIX(1) << "Updating the slot entry for stream id: " << stream_id_
                        << " with pub_refresh_times: " << *entry.pub_refresh_times;
  }
  entry.last_decided_pub_refresh_time = GetLastDecidedPubRefreshTimeString();
  VLOG_WITH_PREFIX(1) << "Updating the slot entry for stream id: " << stream_id_
                      << " with last_decided_pub_refresh_time: "
                      << *entry.last_decided_pub_refresh_time;
  RETURN_NOT_OK(cdc_service_->cdc_state_table_->UpdateEntries({entry}));
  return Status::OK();
}

void CDCSDKVirtualWAL::ResetCommitDecisionVariables() {
  is_txn_in_progress = false;
  should_ship_commit = false;
  curr_active_txn_commit_record = nullptr;
}

bool CDCSDKVirtualWAL::CompareCDCSDKProtoRecords::operator()(
    const TabletRecordInfoPair& new_record, const TabletRecordInfoPair& old_record) const {
  auto old_record_id = old_record.second.first;
  auto new_record_id = new_record.second.first;

  return old_record_id->HasHigherPriorityThan(new_record_id);
}

Status CDCSDKVirtualWAL::CreatePublicationRefreshTabletQueue() {
  if (detect_publication_changes_implicitly_) {
    LOG_WITH_PREFIX(INFO)
        << "Will not create a pub refresh tablet queue as detect_publication_changes_implicitly is "
           "set to true in stream metadata.";
    return Status::OK();
  }

  RSTATUS_DCHECK(
      !tablet_queues_.contains(kPublicationRefreshTabletID), InternalError,
      "Publication Refresh Tablet Queue already exists");
  tablet_queues_[kPublicationRefreshTabletID] = std::queue<std::shared_ptr<CDCSDKProtoRecordPB>>();

  // This will be true in the very first instance of InitVirtualWAL, before any GetConsistentChanges
  // call is made. In the subsequent InitVirtualWAL calls due to restarts, the last txn shipped
  // before restart will have the previous pub refresh time stored in the
  // last_pub_refresh_time, while the last_decided_pub_refresh_time will contain the next pub
  // refresh time.
  if (pub_refresh_times.empty() && last_decided_pub_refresh_time.first == last_pub_refresh_time) {
    return PushNextPublicationRefreshRecord();
  }

  // The commit times present in the pub_refresh_times represent the times at which publication
  // refresh message was sent to the walsender. Inorder to maintain LSN determinism, the pub refresh
  // will be performed at these points in time across restarts.
  for (auto pub_refresh_time : pub_refresh_times) {
    RETURN_NOT_OK(PushPublicationRefreshRecord(pub_refresh_time, true));
  }

  // The last_decided_pub_refresh_time gives us the value of the last record that was pushed
  // into the pub refresh queue. The last_decided_pub_refresh_time.second tells us about the value
  // of the flag cdcsdk_enable_dynamic_table_support corresponding to that record, i.e whether the
  // publication refresh was performed corresponding to the record or not. If true, then the entry
  // would be present in the pub_refresh_times and hence we need not add it to the pub_refresh_queue
  // again.
  if (!last_decided_pub_refresh_time.second) {
    RETURN_NOT_OK(PushPublicationRefreshRecord(last_decided_pub_refresh_time.first, false));
  }

  return Status::OK();
}

Status CDCSDKVirtualWAL::PushNextPublicationRefreshRecord() {
  if (detect_publication_changes_implicitly_) {
    LOG_WITH_PREFIX(INFO)
        << "Will not push any records to the pub refresh tablet queue since "
           "detect_publication_changes_implicitly_ is set to true in stream metadata.";
    return Status::OK();
  }

  auto last_decided_pub_refresh_time_hybrid = HybridTime(last_decided_pub_refresh_time.first);
  HybridTime hybrid_sum;
  if (FLAGS_TEST_cdcsdk_publication_list_refresh_interval_ht_delta > 0) {
    hybrid_sum = HybridTime(
        last_decided_pub_refresh_time.first +
        FLAGS_TEST_cdcsdk_publication_list_refresh_interval_ht_delta);
  } else if (FLAGS_TEST_cdcsdk_use_microseconds_refresh_interval) {
    hybrid_sum = last_decided_pub_refresh_time_hybrid.AddMicroseconds(
        FLAGS_TEST_cdcsdk_publication_list_refresh_interval_micros);
  } else {
    hybrid_sum = last_decided_pub_refresh_time_hybrid.AddSeconds(
        FLAGS_cdcsdk_publication_list_refresh_interval_secs);
  }
  DCHECK(hybrid_sum.ToUint64() > last_decided_pub_refresh_time.first);

  bool should_apply = FLAGS_cdcsdk_enable_dynamic_table_support;
  if (should_apply) {
    pub_refresh_times.insert(hybrid_sum.ToUint64());
  }
  last_decided_pub_refresh_time = {hybrid_sum.ToUint64(), should_apply};

  // Before shipping any LSN with commit time greater than the last_pub_refresh_time, we need
  // to persist the next pub_refresh_time in last_decided_pub_refresh_time field of slot entry. If a
  // publication refresh is to be performed at the next pub_refresh_time, then we also persist it in
  // pub_refresh_times list.
  RETURN_NOT_OK(UpdatePubRefreshInfoInCDCState(should_apply));

  RSTATUS_DCHECK(
      tablet_queues_[kPublicationRefreshTabletID].empty(), InternalError,
      Format("Expected the Publication Refresh Tablet queue to be empty before inserting a record "
             "to it, but it had $0 records"),
      tablet_queues_[kPublicationRefreshTabletID].size());

  return PushPublicationRefreshRecord(hybrid_sum.ToUint64(), should_apply);
}

Status CDCSDKVirtualWAL::PushPublicationRefreshRecord(
    uint64_t pub_refresh_time, bool should_apply) {
  if (detect_publication_changes_implicitly_) {
    LOG_WITH_PREFIX(INFO)
        << "Will not push any records to the pub refresh tablet queue as "
           "detect_publication_changes_implicitly_ is set to true in stream metadata.";
    return Status::OK();
  }
  auto publication_refresh_record = std::make_shared<CDCSDKProtoRecordPB>();
  auto row_message = publication_refresh_record->mutable_row_message();
  row_message->set_commit_time(pub_refresh_time);
  // Set the transaction id in the pub refresh record if it should be sent to the walsender.
  if (should_apply) {
    row_message->set_transaction_id(kDummyTransactionID);
  }
  std::queue<std::shared_ptr<CDCSDKProtoRecordPB>>& tablet_queue =
      tablet_queues_[kPublicationRefreshTabletID];
  tablet_queue.push(publication_refresh_record);
  return Status::OK();
}

bool CDCSDKVirtualWAL::IsPendingDropDrained(const TabletId& tablet_id) const {
  auto cutoff_it = tablets_pending_drop_from_poll_.find(tablet_id);
  if (cutoff_it == tablets_pending_drop_from_poll_.end()) {
    return false;
  }
  auto queue_it = tablet_queues_.find(tablet_id);
  if (queue_it == tablet_queues_.end() || queue_it->second.empty()) {
    // A transaction committed at the cutoff can arrive over several GetChanges batches. Keep
    // polling until its rest is fetched.
    auto req_it = tablet_next_req_map_.find(tablet_id);
    return req_it == tablet_next_req_map_.end() || req_it->second.key.empty() ||
           req_it->second.write_id == 0;
  }
  const auto& head = queue_it->second.front();
  if (!CDCSDKUniqueRecordID::CanFormUniqueRecordId(
          /*is_publication_refresh_record=*/false, head)) {
    return false;
  }
  return CDCSDKUniqueRecordID(/*publication_refresh_record=*/false, head).GetCommitTime() >
         cutoff_it->second;
}

bool CDCSDKVirtualWAL::SkipRecordInUnpublishedWindow(
    const TabletId& tablet_id, uint64_t commit_time) {
  auto it = tablet_unpublished_windows_.find(tablet_id);
  if (it == tablet_unpublished_windows_.end()) {
    return false;
  }
  // A tablet queue is in commit order, so windows the tablet has moved past never apply again.
  auto& windows = it->second;
  while (!windows.empty() && commit_time > windows.front().second) {
    windows.erase(windows.begin());
  }
  if (windows.empty()) {
    tablet_unpublished_windows_.erase(it);
    return false;
  }
  return commit_time > windows.front().first;
}

void CDCSDKVirtualWAL::EraseTabletPollingState(const TabletId& tablet_id) {
  tablet_id_to_table_id_map_.erase(tablet_id);
  tablet_next_req_map_.erase(tablet_id);
  tablet_queues_.erase(tablet_id);
  tablet_last_sent_req_map_.erase(tablet_id);
  for (auto& entry : commit_meta_and_last_req_map_) {
    entry.second.last_sent_req_for_begin_map.erase(tablet_id);
  }
  tablets_pending_drop_from_poll_.erase(tablet_id);
  tablet_unpublished_windows_.erase(tablet_id);
}

std::vector<TabletId> CDCSDKVirtualWAL::GetTabletsForTable(const TableId& table_id) {
  std::vector<TabletId> tablet_ids;
  for (const auto& entry : tablet_id_to_table_id_map_) {
    if (entry.second.contains(table_id)) {
      tablet_ids.push_back(entry.first);
    }
  }
  return tablet_ids;
}

void CDCSDKVirtualWAL::UpdateOidToRelfilenodeMap(
    const std::unordered_map<uint32_t, uint32_t>& new_oid_to_relfilenode) {
  std::unordered_set<uint32_t> oids_to_be_added;
  std::unordered_set<uint32_t> oids_to_be_removed;

  for (const auto& [oid, _] : new_oid_to_relfilenode) {
    // Either a new table is added to the publication or the relfilenode for an existing table has
    // changed.
    if (!oid_to_relfilenode_.contains(oid) ||
        oid_to_relfilenode_[oid] != new_oid_to_relfilenode.at(oid)) {
      oids_to_be_added.insert(oid);
    }
  }

  for (const auto& [oid, _] : oid_to_relfilenode_) {
    // The table has been removed from the publication.
    if (!new_oid_to_relfilenode.contains(oid)) {
      oids_to_be_removed.insert(oid);
    }
  }

  for (const auto& oid_to_be_removed : oids_to_be_removed) {
    VLOG_WITH_PREFIX(1) << "Removing entry [" << oid_to_be_removed << " , "
                        << oid_to_relfilenode_[oid_to_be_removed] << "] from oid_to_relfilenode_";
    oid_to_relfilenode_.erase(oid_to_be_removed);
  }

  for (const auto& oid_to_be_added : oids_to_be_added) {
    VLOG_WITH_PREFIX(1) << "Adding / updating entry [" << oid_to_be_added << " , "
                        << new_oid_to_relfilenode.at(oid_to_be_added) << "] to oid_to_relfilenode_";
    oid_to_relfilenode_[oid_to_be_added] = new_oid_to_relfilenode.at(oid_to_be_added);
  }
}

Status CDCSDKVirtualWAL::UpdatePublicationTableListInternal(
    const std::unordered_set<TableId>& new_tables,
    const std::unordered_map<uint32_t, uint32_t>& new_oid_to_relfilenode, const HostPort hostport,
    const CoarseTimePoint deadline,
    const std::unordered_set<uint32_t>& parent_partition_table_oids,
    std::optional<bool> parent_partition_table_oids_known) {
  std::unordered_set<TableId> tables_to_be_added;
  std::unordered_set<TableId> tables_to_be_removed;

  // Refresh the parent table OIDs so that the pg_inherits filter in DeterminePubRefreshFromMaster
  // reflects the latest published partitioned tables (e.g. after ALTER PUBLICATION ADD TABLE adds
  // a new partitioned table).
  parent_partition_table_oids_ = parent_partition_table_oids;
  if (parent_partition_table_oids_known.has_value()) {
    parent_partition_table_oids_known_ = *parent_partition_table_oids_known;
  }

  for (auto table_id : new_tables) {
    if (!publication_table_list_.contains(table_id)) {
      tables_to_be_added.insert(table_id);
      VLOG_WITH_PREFIX(1) << "Table: " << table_id << " to be added to polling list";
    }
  }

  for (auto table_id : publication_table_list_) {
    if (!new_tables.contains(table_id) && !IsCatalogTableEligibleForCDC(table_id)) {
      tables_to_be_removed.insert(table_id);
      VLOG_WITH_PREFIX(1) << "Table: " << table_id << " to be removed from polling list";
    }
  }

  if (!tables_to_be_added.empty()) {
    // Wait and validate that all the tables to be added to the streaming list have been added to
    // the stream. This is required for the dynamically created tables, as their addition to the
    // stream is done by the master background thread. Calling GetTabletListAndCheckpoint on a table
    // that is yet to be added to the stream will cause it to fail.
    RETURN_NOT_OK(ValidateTablesToBeAddedPresentInStream(tables_to_be_added, deadline));
    for (auto table_id : tables_to_be_added) {
      // Initialize the tablet_queues_, tablet_id_to_table_id_map_, and tablet_next_req_map_.
      // On streams that poll pg_inherits, start at refresh HT - 1: earlier WAL is skipped, while
      // DMLs in the same transaction as the DDL (same commit HT) still ship.
      const uint64_t min_safe_hybrid_time =
          (poll_pg_inherits_ && last_pub_refresh_time > 0) ? last_pub_refresh_time - 1 : 0;
      auto s = GetTabletListAndCheckpoint(
          table_id, hostport, deadline, /*parent_tablet_id=*/"", min_safe_hybrid_time);
      if (!s.ok()) {
        LOG_WITH_PREFIX(WARNING) << s.CloneAndPrepend(
            Format("Error fetching tablet list & checkpoints for table_id: $0", table_id));
        RETURN_NOT_OK(s);
      }
      // A table removed and re-added before its tablet drained (DETACH then ATTACH, or DROP/ADD
      // TABLE) still has its old polling state and queue, which GetTabletListAndCheckpoint keeps.
      // Un-park it and skip only what was committed while the table was out of the publication.
      // Its checkpoint is left alone: unfetched records up to the removal must still ship.
      for (const auto& tablet_id : GetTabletsForTable(table_id)) {
        auto cutoff_it = tablets_pending_drop_from_poll_.find(tablet_id);
        if (cutoff_it == tablets_pending_drop_from_poll_.end()) {
          continue;
        }
        if (min_safe_hybrid_time > cutoff_it->second) {
          tablet_unpublished_windows_[tablet_id].emplace_back(
              cutoff_it->second, min_safe_hybrid_time);
        }
        tablets_pending_drop_from_poll_.erase(cutoff_it);
      }
      publication_table_list_.insert(table_id);
      VLOG_WITH_PREFIX(1) << "Table: " << table_id << " added to polling list";
    }
  }

  if (!tables_to_be_removed.empty()) {
    for (auto table_id : tables_to_be_removed) {
      publication_table_list_.erase(table_id);
      auto tablet_list = GetTabletsForTable(table_id);
      for (auto tablet : tablet_list) {
        bool all_tables_deleted_for_tablet = false;
        if (tablet_id_to_table_id_map_.contains(tablet)) {
          tablet_id_to_table_id_map_[tablet].erase(table_id);
          if (tablet_id_to_table_id_map_[tablet].empty()) {
            all_tables_deleted_for_tablet = true;
          }
        }

        if (!all_tables_deleted_for_tablet) {
          continue;
        }

        if (!poll_pg_inherits_ || last_pub_refresh_time == 0) {
          EraseTabletPollingState(tablet);
          continue;
        }

        tablets_pending_drop_from_poll_[tablet] = last_pub_refresh_time;
        if (IsPendingDropDrained(tablet)) {
          EraseTabletPollingState(tablet);
        }
      }
      VLOG_WITH_PREFIX(1) << "Table: " << table_id << " removed from the polling list";
    }
  }

  // Update the oid_to_relfilenode_ map according to the newly added / removed table_ids.
  UpdateOidToRelfilenodeMap(new_oid_to_relfilenode);

  return Status::OK();
}

std::set<uint64_t> CDCSDKVirtualWAL::ParsePubRefreshTimes(
    const std::string& pub_refresh_times_str) {
  std::set<uint64_t> pub_refresh_times_result;

  if (pub_refresh_times_str.empty()) {
    return pub_refresh_times_result;
  }

  std::istringstream iss(pub_refresh_times_str);
  std::string token;
  while (std::getline(iss, token, ',')) {
    pub_refresh_times_result.insert(std::stoull(token));
  }

  return pub_refresh_times_result;
}

std::pair<uint64_t, bool> CDCSDKVirtualWAL::ParseLastDecidedPubRefreshTime(
    const std::string& last_decided_pub_refresh_time_str) {
  DCHECK(!last_decided_pub_refresh_time_str.empty());

  char lastChar = last_decided_pub_refresh_time_str.back();
  DCHECK(lastChar == 'T' || lastChar == 'F');

  std::string commit_time_str =
      last_decided_pub_refresh_time_str.substr(0, last_decided_pub_refresh_time_str.size() - 1);
  uint64_t commit_time;

  commit_time = std::stoull(commit_time_str);

  return std::make_pair(commit_time, lastChar == 'T');
}

std::string CDCSDKVirtualWAL::GetPubRefreshTimesString() {
  if (pub_refresh_times.empty()) {
    return "";
  }

  std::ostringstream oss;
  auto iter = pub_refresh_times.begin();
  oss << *iter;
  ++iter;
  for (; iter != pub_refresh_times.end(); ++iter) {
    oss << "," << *iter;
  }
  return oss.str();
}

std::string CDCSDKVirtualWAL::GetLastDecidedPubRefreshTimeString() {
  if (last_decided_pub_refresh_time.first == 0) {
    return "";
  }
  std::ostringstream oss;

  oss << last_decided_pub_refresh_time.first;
  if (last_decided_pub_refresh_time.second) {
    oss << 'T';
  } else {
    oss << 'F';
  }
  return oss.str();
}

Status CDCSDKVirtualWAL::ValidateTablesToBeAddedPresentInStream(
    const std::unordered_set<TableId>& tables_to_be_added, const CoarseTimePoint deadline) {
  CoarseTimePoint now = CoarseMonoClock::now();
  auto duration = std::chrono::duration_cast<std::chrono::nanoseconds>(
      deadline - now - std::chrono::milliseconds(1));
  MonoDelta timeout = MonoDelta::FromNanoseconds(duration.count());

  RETURN_NOT_OK(WaitFor(
      [&]() -> Result<bool> {
        auto stream_metadata_result =
            cdc_service_->GetStream(stream_id_, RefreshStreamMapOption::kAlways);
        if (!stream_metadata_result.ok()) {
          LOG_WITH_PREFIX(WARNING) << "Unable to get stream metadata for stream id: " << stream_id_
                                   << " " << ResultToStatus(stream_metadata_result);
          return false;
        }
        const auto& stream_metadata = **stream_metadata_result;

        std::unordered_set<TableId> tables_in_stream;
        for (const auto& table_id : stream_metadata.GetTableIds()) {
          tables_in_stream.insert(table_id);
        }

        bool all_tables_present_in_stream = true;

        for (const auto& table_id : tables_to_be_added) {
          all_tables_present_in_stream &= tables_in_stream.contains(table_id);
        }

        return all_tables_present_in_stream;
      },
      timeout, "Timed out waiting for table to get added to the stream"));

  return Status::OK();
}

std::vector<TabletId> CDCSDKVirtualWAL::GetTabletIdsFromVirtualWAL() {
  std::vector<TabletId> tablet_ids;
  for (auto& entry : tablet_queues_) {
    tablet_ids.push_back(entry.first);
  }
  return tablet_ids;
}

bool CDCSDKVirtualWAL::IsCatalogTableEligibleForCDC(const TableId& table_id) const {
  return table_id == pg_class_table_id_ || table_id == pg_publication_rel_table_id_ ||
         table_id == pg_inherits_table_id_ || table_id == pg_replication_origin_table_id_ ||
         table_id == pg_publication_table_id_ ||
         (FLAGS_ysql_yb_enable_replication_slot_transactional_ddl &&
          std::ranges::any_of(kTxnDdlCatalogTableOids, [&](uint32_t table_oid) {
            return table_id == GetPgsqlTableId(pg_database_oid_, table_oid);
          }));
}

bool CDCSDKVirtualWAL::IsDmlOnPgCatalogTableForDetectingDDL(
    const std::shared_ptr<CDCSDKProtoRecordPB>& record) const {
  if (!FLAGS_ysql_yb_enable_replication_slot_transactional_ddl) {
    return false;
  }

  const auto& row_message = record->row_message();
  const auto& table_id = row_message.table_id();
  if (table_id == pg_class_table_id_) {
    if (row_message.op() == RowMessage_Op_UPDATE) {
      return true;
    }

    // With packed-row, an UPDATE is reported as an INSERT.
    if (row_message.op() == RowMessage_Op_INSERT) {
      auto oid = GetPgCatalogUint32Column(row_message, "oid", /* use_new_tuple */ true);
      return oid && GetPublishedTableIdForOid(*oid).has_value();
    }
    return false;
  }

  // ALTER SCHEMA ... RENAME TO writes only pg_namespace. With packed-row, its UPDATE is reported
  // as an INSERT.
  if (table_id == pg_namespace_table_id_) {
    return row_message.op() == RowMessage_Op_UPDATE || row_message.op() == RowMessage_Op_INSERT;
  }
  return table_id == pg_attribute_table_id_;
}

CDCSDKVirtualWAL::PubRefreshTrigger CDCSDKVirtualWAL::DeterminePubRefreshFromMasterRecord(
    const RecordInfo& record_info) {
  auto const& record = record_info.second;
  auto table_id = record->row_message().table_id();

  // The record is a BEGIN / COMMIT.
  if (table_id.empty()) {
    return PubRefreshTrigger::kNone;
  } else if (table_id == pg_class_table_id_) {
    if (FLAGS_enable_table_rewrite_for_cdcsdk_table && CheckForTableRewriteOrDrop(record)) {
      // CheckForTableRewriteOrDrop() reports a drop as a DELETE, a rewrite as an INSERT / UPDATE.
      const bool is_drop = record->row_message().op() == RowMessage_Op_DELETE;
      LOG_WITH_PREFIX(INFO) << "Table " << (is_drop ? "drop" : "rewrite")
                            << " detected, will trigger a publication refresh";
      return is_drop ? PubRefreshTrigger::kTableDropped : PubRefreshTrigger::kTableRewritten;
    }

    // We are only interested in INSERTS to pg_class when pub_all_tables is true. Also we are only
    // interested in tables (relations) but pg_class can get entries for indexes, views etc. We only
    // signal for a pub refresh when an entry is INSERTED into pg_class table for a relation.
    auto relkind = GetPgCatalogInt8Column(
        record->row_message(), "relkind", true /* use_new_tuple */);
    if (!pub_all_tables_ || record->row_message().op() != RowMessage_Op_INSERT || !relkind ||
        *relkind != 'r') {
      return PubRefreshTrigger::kNone;
    }

    return PubRefreshTrigger::kTableCreated;
  } else if (table_id == pg_publication_rel_table_id_ ||
             (FLAGS_ysql_yb_enable_replication_slot_transactional_ddl &&
              table_id == pg_publication_rel_prpubid_index_table_id_)) {
    // With transactional DDL only the prpubid index entry triggers the refresh. It is written after
    // its pg_publication_rel row (for both insert and delete), so a read at its record_time sees
    // the row and the index entry together..
    if (FLAGS_ysql_yb_enable_replication_slot_transactional_ddl &&
        table_id == pg_publication_rel_table_id_) {
      return PubRefreshTrigger::kNone;
    }

    if (record->row_message().op() != RowMessage_Op_INSERT &&
        record->row_message().op() != RowMessage_Op_DELETE) {
      return PubRefreshTrigger::kNone;
    }

    if (record->row_message().op() == RowMessage_Op_DELETE) {
      return PubRefreshTrigger::kPublicationTableChanged;
    }

    auto pub_oid = GetPgCatalogUint32Column(
        record->row_message(), "prpubid", true /* use_new_tuple */);
    if (!pub_oid || !publications_list_.contains(*pub_oid)) {
      return PubRefreshTrigger::kNone;
    }

    return PubRefreshTrigger::kPublicationTableChanged;
  } else if (table_id == pg_inherits_table_id_) {
    // FOR ALL TABLES already includes every user table. ATTACH/DETACH do not change that set;
    // CREATE TABLE ... PARTITION OF is handled via pg_class INSERT (relkind 'r').
    // Old walsender (parent_partition_table_oids_known_ false) matches pre-change behavior: do not
    // refresh from pg_inherits.
    if (pub_all_tables_ || !parent_partition_table_oids_known_) {
      return PubRefreshTrigger::kNone;
    }

    // DETACH PARTITION CONCURRENTLY's first transaction only UPDATEs inhdetachpending. The
    // walsender's refresh runs without an active snapshot, so find_inheritance_children still
    // returns the partition until the second transaction DELETEs the row.
    const auto op = record->row_message().op();
    const bool is_delete = op == RowMessage_Op_DELETE;
    const bool is_insert = op == RowMessage_Op_INSERT;
    if (!is_insert && !is_delete) {
      return PubRefreshTrigger::kNone;
    }

    // INSERT carries values on the new tuple. DELETE ships only key columns on the old tuple.
    auto inhrelid = GetPgCatalogUint32Column(
        record->row_message(), "inhrelid", !is_delete /* use_new_tuple */);
    auto inhparent = GetPgCatalogUint32Column(
        record->row_message(), "inhparent", !is_delete /* use_new_tuple */);

    if (is_delete) {
      if (!inhrelid) {
        LOG_WITH_PREFIX(INFO)
            << "Partition hierarchy change detected in pg_inherits (DETACH) "
            << "but inhrelid was missing; triggering a publication refresh"
            << ", record commit_time: " << record_info.first->GetCommitTime();
        return PubRefreshTrigger::kPartitionHierarchyChanged;
      }
      // Computed parent set (possibly empty): only refresh if this child is a published parent or
      // a polled leaf.
      const bool detached_tracked_parent = parent_partition_table_oids_.contains(*inhrelid);
      const bool detached_polled_leaf =
          GetPublishedTableIdForOid(*inhrelid).has_value();
      if (!detached_tracked_parent && !detached_polled_leaf) {
        VLOG_WITH_PREFIX(1) << "Ignoring pg_inherits DETACH for inhrelid: " << *inhrelid
                            << " (not a published parent or polled leaf)";
        return PubRefreshTrigger::kNone;
      }
      LOG_WITH_PREFIX(INFO) << "Partition hierarchy change detected in pg_inherits (DETACH)"
                            << ", will trigger a publication refresh"
                            << ", record commit_time: " << record_info.first->GetCommitTime()
                            << ", inhrelid: " << *inhrelid;
      return PubRefreshTrigger::kPartitionHierarchyChanged;
    }

    // Missing value columns: fail open and refresh rather than drop an ATTACH.
    if (!inhrelid || !inhparent) {
      LOG_WITH_PREFIX(INFO)
          << "Partition hierarchy change detected in pg_inherits (ATTACH/CREATE) "
          << "but inhrelid/inhparent was missing; triggering a publication refresh"
          << ", record commit_time: " << record_info.first->GetCommitTime();
      return PubRefreshTrigger::kPartitionHierarchyChanged;
    }

    // Only trigger a publication refresh if the parent table is one of the published partitioned
    // tables.
    if (!parent_partition_table_oids_.contains(*inhparent)) {
      VLOG_WITH_PREFIX(1) << "Ignoring pg_inherits change for inhparent: " << *inhparent
                          << ", inhrelid: " << *inhrelid << " (parent not in publication)";
      return PubRefreshTrigger::kNone;
    }

    LOG_WITH_PREFIX(INFO) << "Partition hierarchy change detected in pg_inherits (ATTACH/CREATE)"
                          << ", will trigger a publication refresh"
                          << ", record commit_time: " << record_info.first->GetCommitTime()
                          << ", inhrelid: " << *inhrelid
                          << ", inhparent: " << *inhparent;
    return PubRefreshTrigger::kPartitionHierarchyChanged;
  } else if (table_id == pg_replication_origin_table_id_) {
    if (record->row_message().op() != RowMessage_Op_INSERT &&
        record->row_message().op() != RowMessage_Op_DELETE) {
      return PubRefreshTrigger::kNone;
    }
    return PubRefreshTrigger::kReplicationOriginChanged;
  } else if (table_id == pg_publication_table_id_) {
    if (record->row_message().op() != RowMessage_Op_UPDATE) {
      return PubRefreshTrigger::kNone;
    }

    auto pub_oid =
        GetPgCatalogUint32Column(record->row_message(), "oid", true /* use_new_tuple */);
    if (!pub_oid || !publications_list_.contains(*pub_oid)) {
      return PubRefreshTrigger::kNone;
    }

    return PubRefreshTrigger::kPublicationUpdated;
  }

  if (FLAGS_ysql_yb_enable_replication_slot_transactional_ddl &&
    (table_id == pg_attribute_table_id_ || table_id == pg_namespace_table_id_)) {
    return PubRefreshTrigger::kNone;
  }

  // We should only receive records corresponding to pg_class, pg_attribute and pg_namespace (when
  // detecting DDL from catalog DML), pg_publication_rel, pg_inherits, pg_replication_origin and
  // pg_publication
  // tables. Only possibility of reaching here is when a DDL record is sent from sys catalog tablet,
  // for ex: when a new slot is created, the existing slot sees the CHANGE_METADATA_OP used for
  // setting retention barriers and sends a DDL record.
  LOG_IF(DFATAL, record->row_message().op() != RowMessage_Op_DDL)
      << "Records from an unexpected table: " << table_id
      << " received from sys catalog tablet in virtual WAL."
      << " pg_class_table_id_ = " << pg_class_table_id_
      << " pg_attribute_table_id_ = " << pg_attribute_table_id_
      << " pg_namespace_table_id_ = " << pg_namespace_table_id_
      << " pg_publication_rel_table_id_ = " << pg_publication_rel_table_id_
      << " pg_publication_rel_prpubid_index_table_id_ = "
      << pg_publication_rel_prpubid_index_table_id_
      << " pg_inherits_table_id_ = " << pg_inherits_table_id_
      << " pg_replication_origin_table_id_ = " << pg_replication_origin_table_id_
      << " pg_publication_table_id_ = " << pg_publication_table_id_;
  return PubRefreshTrigger::kNone;
}

Status CDCSDKVirtualWAL::AddSyntheticDDLRecordFromCatalogDML(
    const std::shared_ptr<CDCSDKProtoRecordPB>& record, GetConsistentChangesResponsePB* resp,
    GetConsistentChangesRespMetadata* metadata, uint64_t* resp_records_size) {
  const auto& row_message = record->row_message();

  // A pg_namespace change doesn't name the tables in the schema, so its DDL record has no table
  // ID. The walsender then invalidates its cache entries for all tables.
  std::optional<TableId> affected_table_id;
  if (row_message.table_id() != pg_namespace_table_id_) {
    affected_table_id = VERIFY_RESULT(GetPublishedTableIdFromPgCatalogRecord(record));

    // Caller must ensure that the code never reaches here if this is not a catalog DML record.
    // The check is performed earlier in GetConsistentChangesInternal.
    RSTATUS_DCHECK(
        affected_table_id, InternalError, "Table id is not found for catalog DML record");
  }

  auto* ddl_record = resp->add_cdc_sdk_proto_records();
  auto* ddl_row_message = ddl_record->mutable_row_message();
  ddl_row_message->set_op(RowMessage_Op_DDL);
  if (affected_table_id) {
    ddl_row_message->set_table_id(*affected_table_id);
  }
  ddl_row_message->set_commit_time(row_message.commit_time());
  if (row_message.has_record_time()) {
    ddl_row_message->set_record_time(row_message.record_time());
  }
  if (row_message.has_transaction_id()) {
    ddl_row_message->set_transaction_id(row_message.transaction_id());
  }
  ddl_row_message->set_pg_lsn(row_message.pg_lsn());
  ddl_row_message->set_pg_transaction_id(row_message.pg_transaction_id());
  last_seen_ddl_commit_time_ = HybridTime(row_message.commit_time());
  metadata->ddl_records++;
  *resp_records_size += ddl_record->ByteSizeLong();

  VLOG_WITH_PREFIX(1) << "Shipping synthetic DDL record from catalog DML: "
                      << ddl_record->ShortDebugString();
  return Status::OK();
}

std::optional<TableId> CDCSDKVirtualWAL::GetPublishedTableIdForOid(uint32_t oid) const {
  auto it = oid_to_relfilenode_.find(oid);
  const auto relfilenode = it != oid_to_relfilenode_.end() ? it->second : oid;
  auto table_id = GetPgsqlTableId(pg_database_oid_, relfilenode);
  if (!publication_table_list_.contains(table_id)) {
    return std::nullopt;
  }
  return table_id;
}

Result<std::optional<TableId>> CDCSDKVirtualWAL::GetPublishedTableIdFromPgCatalogRecord(
    const std::shared_ptr<CDCSDKProtoRecordPB>& record) const {
  const auto& row_message = record->row_message();
  const auto& table_id = row_message.table_id();

  if (table_id == pg_attribute_table_id_) {
    if (row_message.op() != RowMessage_Op_INSERT && row_message.op() != RowMessage_Op_UPDATE &&
        row_message.op() != RowMessage_Op_DELETE) {
      return std::nullopt;
    }

    const bool use_new_tuple = row_message.op() != RowMessage_Op_DELETE;
    auto attrelid = GetPgCatalogUint32Column(row_message, "attrelid", use_new_tuple);
    RSTATUS_DCHECK(attrelid, IllegalState, "attrelid not found in pg_attribute record");

    auto affected_table_id = GetPublishedTableIdForOid(*attrelid);
    if (!affected_table_id) {
      VLOG_WITH_PREFIX(2) << "Ignoring pg_attribute change for unpublished table oid " << *attrelid;
    }
    return affected_table_id;
  }

  if (table_id == pg_class_table_id_) {
    if (row_message.op() != RowMessage_Op_INSERT && row_message.op() != RowMessage_Op_UPDATE) {
      return std::nullopt;
    }

    auto oid = GetPgCatalogUint32Column(row_message, "oid", /* use_new_tuple */ true);
    if (!oid) {
      VLOG_WITH_PREFIX(2) << "oid not found in pg_class entry";
      return std::nullopt;
    }

    auto affected_table_id = GetPublishedTableIdForOid(*oid);
    if (!affected_table_id) {
      VLOG_WITH_PREFIX(2) << "Ignoring pg_class change for unpublished table oid " << *oid;
    }
    return affected_table_id;
  }

  return std::nullopt;
}

bool CDCSDKVirtualWAL::CheckForTableRewriteOrDrop(std::shared_ptr<CDCSDKProtoRecordPB> record) {
  auto row_message = record->row_message();
  // A DELETE record carries the row's key only in the old tuple.
  auto oid = GetPgCatalogUint32Column(
      row_message, "oid", row_message.op() != RowMessage_Op_DELETE /* use_new_tuple */);
  if (!oid || !oid_to_relfilenode_.contains(*oid)) {
    return false;
  }

  // Drop table case.
  if (row_message.op() == RowMessage_Op_DELETE) {
    VLOG_WITH_PREFIX(1) << "Dropping of table with OID: " << *oid << " has been detected";
    return true;
  }

  if (row_message.op() == RowMessage_Op_INSERT || row_message.op() == RowMessage_Op_UPDATE) {
    auto new_rel_file_node =
        GetPgCatalogUint32Column(row_message, "relfilenode", true /* use_new_tuple */);
    if (!new_rel_file_node) {
      LOG_WITH_PREFIX(DFATAL) << "relfilenode column not found in pg_class record for OID: "
                              << *oid;
      return false;
    }

    // Table re-write case.
    if (*new_rel_file_node != oid_to_relfilenode_[*oid]) {
      VLOG_WITH_PREFIX(1) << "Rewrite of table with OID " << *oid
                          << " has been detected. Old relfilenode: " << oid_to_relfilenode_[*oid]
                          << " new relfilenode: " << *new_rel_file_node;
      return true;
    }
  }

  return false;
}

std::shared_ptr<CDCServiceProxy> CDCSDKVirtualWAL::GetCDCServiceProxy(HostPort hostport) {
  if (FLAGS_cdc_enable_local_rpc_in_virtual_wal) {
    if (local_cdc_service_proxy_ == nullptr) {
      local_cdc_service_proxy_ =
          std::make_shared<CDCServiceProxy>(&cdc_service_->client()->proxy_cache(), HostPort());
    }
    return local_cdc_service_proxy_;
  }

  return cdc_service_->GetCDCServiceProxy(hostport);
}

} // namespace yb::cdc
