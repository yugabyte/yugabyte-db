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

#include "yb/cdc/cdc_state_table.h"

#include "yb/client/client.h"
#include "yb/client/error.h"
#include "yb/client/schema.h"
#include "yb/client/session.h"
#include "yb/client/table_handle.h"
#include "yb/client/yb_op.h"
#include "yb/client/yb_table_name.h"

#include "yb/common/constants.h"
#include "yb/common/ql_protocol.messages.h"
#include "yb/common/ql_type.h"
#include "yb/common/ql_value.h"
#include "yb/common/schema_pbutil.h"

#include "yb/master/master_defaults.h"
#include "yb/master/master_ddl.pb.h"

#include "yb/util/atomic.h"
#include "yb/util/logging.h"
#include "yb/util/shared_lock.h"
#include "yb/util/stol_utils.h"
#include "yb/util/string_util.h"
#include "yb/util/sync_point.h"

#include "yb/yql/cql/ql/util/statement_result.h"

DEFINE_RUNTIME_int32(cdc_state_table_num_tablets, 0,
    "Number of tablets to use when creating the CDC state table. "
    "0 to use the same default num tablets as for regular tables.");

DEFINE_RUNTIME_bool(enable_cdc_state_table_caching, true,
    "Enable caching the cdc_state table schema.");

#define VERIFY_PARSE_COLUMN(expr) \
  VERIFY_RESULT_PREPEND( \
      (expr), Format( \
                  "Failed to parse $0 column from $1 row $2", column_name, \
                  kCdcStateYBTableName.table_name(), entry->key.ToString()))

namespace yb::cdc {

static const char* const kCdcTabletId = "tablet_id";
constexpr size_t kCdcTabletIdIdx = 0;
static const char* const kCdcStreamId = "stream_id";
constexpr size_t kCdcStreamIdIdx = 1;
static const char* const kCdcCheckpoint  = "checkpoint";
static const char* const kCdcData = "data";
static const char* const kCdcLastReplicationTime = "last_replication_time";
static const char* const kCDCSDKSafeTime = "cdc_sdk_safe_time";
static const char* const kCDCSDKActiveTime = "active_time";
static const char* const kCDCSDKSnapshotKey = "snapshot_key";
static const char* const kCDCSDKConfirmedFlushLSN = "confirmed_flush_lsn";
static const char* const kCDCSDKRestartLSN = "restart_lsn";
static const char* const kCDCSDKXmin = "xmin";
static const char* const kCDCSDKRecordIdCommitTime = "record_id_commit_time";
static const char* const kCDCSDKLastPubRefreshTime = "last_pub_refresh_time";
static const char* const kCDCSDKPubRefreshTimes = "pub_refresh_times";
static const char* const kCDCSDKLastDecidedPubRefreshTime = "last_decided_pub_refresh_time";
static const char* const kCDCSDKStartHashRange = "start_hash_range";
static const char* const kCDCSDKEndHashRange = "end_hash_range";
static const char* const kCDCSDKActivePid = "active_pid";
static const char* const kCdcTableSlotHostTserver = "slot_host_tserver";
static const char* const kCdcTableSlotLastSentTime = "slot_last_sent_time";
static const char* const kCdcTableSlotChangeEventCount = "slot_change_event_count";
static const char* const kCdcTableSlotTrafficSent = "slot_traffic_sent";
static const char* const kCdcTableSlotPgStats = "slot_pg_stats";

namespace {
const client::YBTableName kCdcStateYBTableName(
    YQL_DATABASE_CQL, master::kSystemNamespaceName, kCdcStateTableName);

std::optional<std::string> GetValueFromMap(const QLMapValuePB& map_value, const std::string& key) {
  for (int index = 0; index < map_value.keys_size(); ++index) {
    if (map_value.keys(index).string_value() == key) {
      return map_value.values(index).string_value();
    }
  }
  return std::nullopt;
}

template <class T>
Result<std::optional<T>> GetIntValueFromMap(const QLMapValuePB& map_value, const std::string& key) {
  auto str_value = GetValueFromMap(map_value, key);
  if (!str_value) {
    return std::nullopt;
  }

  return CheckedStol<T>(*str_value);
}

Result<std::optional<uint32_t>> GetUInt32ValueFromMap(
    const QLMapValuePB& map_value, const std::string& key) {
  auto str_value = GetValueFromMap(map_value, key);
  if (!str_value) {
    return std::nullopt;
  }

  return CheckedStoui(*str_value);
}

void SerializeEntry(
    const CDCStateTableKey& key, client::TableHandle* cdc_table, QLWriteRequestMsg* req,
    const bool replace_full_map = false) {
  DCHECK(key.stream_id && !key.tablet_id.empty());

  QLAddStringHashValue(req, key.tablet_id);
  QLAddStringRangeValue(req, key.CompositeStreamId());
}

void SerializeEntry(
    const CDCStateTableEntry& entry, client::TableHandle* cdc_table, QLWriteRequestMsg* req,
    const bool replace_full_map = false) {
  SerializeEntry(entry.key, cdc_table, req);

  if (entry.checkpoint) {
    cdc_table->AddStringColumnValue(req, kCdcCheckpoint, entry.checkpoint->ToString());
  }

  if (entry.last_replication_time) {
    cdc_table->AddTimestampColumnValue(req, kCdcLastReplicationTime, *entry.last_replication_time);
  }

  if (replace_full_map) {
    QLMapValueMsg* map_value_pb = nullptr;
    auto get_map_value_pb = [&map_value_pb, &req, &cdc_table]() {
      if (!map_value_pb) {
        map_value_pb = client::AddMapColumn(req, cdc_table->ColumnId(kCdcData));
      }
      return map_value_pb;
    };

    if (entry.active_time) {
      client::AddMapEntryToColumn(
          get_map_value_pb(), kCDCSDKActiveTime, AsString(*entry.active_time));
    }

    if (entry.cdc_sdk_safe_time) {
      client::AddMapEntryToColumn(
          get_map_value_pb(), kCDCSDKSafeTime, AsString(*entry.cdc_sdk_safe_time));
    }

    if (entry.snapshot_key) {
      client::AddMapEntryToColumn(get_map_value_pb(), kCDCSDKSnapshotKey, *entry.snapshot_key);
    }

    if (entry.confirmed_flush_lsn) {
      client::AddMapEntryToColumn(
          get_map_value_pb(), kCDCSDKConfirmedFlushLSN, AsString(*entry.confirmed_flush_lsn));
    }

    if (entry.restart_lsn) {
      client::AddMapEntryToColumn(
          get_map_value_pb(), kCDCSDKRestartLSN, AsString(*entry.restart_lsn));
    }

    if (entry.xmin) {
      client::AddMapEntryToColumn(get_map_value_pb(), kCDCSDKXmin, AsString(*entry.xmin));
    }

    if (entry.record_id_commit_time) {
      client::AddMapEntryToColumn(
          get_map_value_pb(), kCDCSDKRecordIdCommitTime, AsString(*entry.record_id_commit_time));
    }

    if (entry.last_pub_refresh_time) {
      client::AddMapEntryToColumn(
          get_map_value_pb(), kCDCSDKLastPubRefreshTime, AsString(*entry.last_pub_refresh_time));
    }

    if (entry.active_pid) {
      client::AddMapEntryToColumn(
          get_map_value_pb(), kCDCSDKActivePid, AsString(*entry.active_pid));
    }

    if (entry.vwal_instance_id) {
      client::AddMapEntryToColumn(
          get_map_value_pb(), kCDCSDKVWALInstanceId, *entry.vwal_instance_id);
    }

    if (entry.slot_host_tserver) {
      client::AddMapEntryToColumn(
          get_map_value_pb(), kCdcTableSlotHostTserver, *entry.slot_host_tserver);
    }

    if (entry.slot_last_sent_time) {
      client::AddMapEntryToColumn(
          get_map_value_pb(), kCdcTableSlotLastSentTime, AsString(*entry.slot_last_sent_time));
    }

    if (entry.slot_change_event_count) {
      client::AddMapEntryToColumn(
          get_map_value_pb(), kCdcTableSlotChangeEventCount,
          AsString(*entry.slot_change_event_count));
    }

    if (entry.slot_traffic_sent) {
      client::AddMapEntryToColumn(
          get_map_value_pb(), kCdcTableSlotTrafficSent, AsString(*entry.slot_traffic_sent));
    }

    if (entry.slot_pg_stats) {
      client::AddMapEntryToColumn(get_map_value_pb(), kCdcTableSlotPgStats, *entry.slot_pg_stats);
    }

    if (entry.pub_refresh_times) {
      client::AddMapEntryToColumn(
          get_map_value_pb(), kCDCSDKPubRefreshTimes, AsString(*entry.pub_refresh_times));
    }

    if (entry.last_decided_pub_refresh_time) {
      client::AddMapEntryToColumn(
          get_map_value_pb(), kCDCSDKLastDecidedPubRefreshTime,
          AsString(*entry.last_decided_pub_refresh_time));
    }

    if (entry.start_hash_range) {
      client::AddMapEntryToColumn(
          get_map_value_pb(), kCDCSDKStartHashRange, AsString(*entry.start_hash_range));
    }

    if (entry.end_hash_range) {
      client::AddMapEntryToColumn(
          get_map_value_pb(), kCDCSDKEndHashRange, AsString(*entry.end_hash_range));
    }
  } else {
    if (entry.active_time) {
      client::UpdateMapUpsertKeyValue(
          req, cdc_table->ColumnId(kCdcData), kCDCSDKActiveTime, AsString(*entry.active_time));
    }

    if (entry.cdc_sdk_safe_time) {
      client::UpdateMapUpsertKeyValue(
          req, cdc_table->ColumnId(kCdcData), kCDCSDKSafeTime, AsString(*entry.cdc_sdk_safe_time));
    }

    if (entry.snapshot_key) {
      client::UpdateMapUpsertKeyValue(
          req, cdc_table->ColumnId(kCdcData), kCDCSDKSnapshotKey, *entry.snapshot_key);
    }

    if (entry.confirmed_flush_lsn) {
      client::UpdateMapUpsertKeyValue(
          req, cdc_table->ColumnId(kCdcData), kCDCSDKConfirmedFlushLSN,
          AsString(*entry.confirmed_flush_lsn));
    }

    if (entry.restart_lsn) {
      client::UpdateMapUpsertKeyValue(
          req, cdc_table->ColumnId(kCdcData), kCDCSDKRestartLSN, AsString(*entry.restart_lsn));
    }

    if (entry.xmin) {
      client::UpdateMapUpsertKeyValue(
          req, cdc_table->ColumnId(kCdcData), kCDCSDKXmin, AsString(*entry.xmin));
    }

    if (entry.record_id_commit_time) {
      client::UpdateMapUpsertKeyValue(
          req, cdc_table->ColumnId(kCdcData), kCDCSDKRecordIdCommitTime,
          AsString(*entry.record_id_commit_time));
    }

    if (entry.last_pub_refresh_time) {
      client::UpdateMapUpsertKeyValue(
          req, cdc_table->ColumnId(kCdcData), kCDCSDKLastPubRefreshTime,
          AsString(*entry.last_pub_refresh_time));
    }

    if (entry.active_pid) {
      client::UpdateMapUpsertKeyValue(
          req, cdc_table->ColumnId(kCdcData), kCDCSDKActivePid,
          AsString(*entry.active_pid));
    }

    if (entry.vwal_instance_id) {
      client::UpdateMapUpsertKeyValue(
          req, cdc_table->ColumnId(kCdcData), kCDCSDKVWALInstanceId, *entry.vwal_instance_id);
    }

    if (entry.slot_host_tserver) {
      client::UpdateMapUpsertKeyValue(
          req, cdc_table->ColumnId(kCdcData), kCdcTableSlotHostTserver, *entry.slot_host_tserver);
    }

    if (entry.slot_last_sent_time) {
      client::UpdateMapUpsertKeyValue(
          req, cdc_table->ColumnId(kCdcData), kCdcTableSlotLastSentTime,
          AsString(*entry.slot_last_sent_time));
    }

    if (entry.slot_change_event_count) {
      client::UpdateMapUpsertKeyValue(
          req, cdc_table->ColumnId(kCdcData), kCdcTableSlotChangeEventCount,
          AsString(*entry.slot_change_event_count));
    }

    if (entry.slot_traffic_sent) {
      client::UpdateMapUpsertKeyValue(
          req, cdc_table->ColumnId(kCdcData), kCdcTableSlotTrafficSent,
          AsString(*entry.slot_traffic_sent));
    }

    if (entry.slot_pg_stats) {
      client::UpdateMapUpsertKeyValue(
          req, cdc_table->ColumnId(kCdcData), kCdcTableSlotPgStats, *entry.slot_pg_stats);
    }

    if (entry.pub_refresh_times) {
      client::UpdateMapUpsertKeyValue(
          req, cdc_table->ColumnId(kCdcData), kCDCSDKPubRefreshTimes,
          AsString(*entry.pub_refresh_times));
    }

    if (entry.last_decided_pub_refresh_time) {
      client::UpdateMapUpsertKeyValue(
          req, cdc_table->ColumnId(kCdcData), kCDCSDKLastDecidedPubRefreshTime,
          AsString(*entry.last_decided_pub_refresh_time));
    }

    if (entry.start_hash_range) {
      client::UpdateMapUpsertKeyValue(
          req, cdc_table->ColumnId(kCdcData), kCDCSDKStartHashRange,
          AsString(*entry.start_hash_range));
    }

    if (entry.end_hash_range) {
      client::UpdateMapUpsertKeyValue(
          req, cdc_table->ColumnId(kCdcData), kCDCSDKEndHashRange, AsString(*entry.end_hash_range));
    }
  }
}

// Adds data[key] = value as an operand of and_condition.
template <class ConditionPB>
void AddDataEntryCondition(
    const client::TableHandle* cdc_table,
    const CDCStateTable::DataEntryCondition& data_entry_condition, ConditionPB* and_condition) {
  auto* condition = and_condition->add_operands()->mutable_condition();
  condition->set_op(QL_OP_EQUAL);
  auto* data_entry = condition->add_operands()->mutable_subscripted_col();
  data_entry->set_column_id(cdc_table->ColumnId(kCdcData));
  SetStringValue(*data_entry->add_subscript_args()->mutable_value(), data_entry_condition.key);
  SetStringValue(*condition->add_operands()->mutable_value(), data_entry_condition.value);
}

Status DeserializeColumn(
    const QLValue& column, const std::string& column_name, CDCStateTableEntry* entry) {
  if (column.IsNull()) {
    return Status::OK();
  }

  if (column_name == kCdcCheckpoint) {
    entry->checkpoint = VERIFY_PARSE_COLUMN(OpId::FromString(column.string_value()));
  } else if (column_name == kCdcLastReplicationTime) {
    entry->last_replication_time = column.timestamp_value().ToInt64();
  } else if (column_name == kCdcData) {
    const auto& map_value = column.map_value();

    auto active_time_result =
        VERIFY_PARSE_COLUMN(GetIntValueFromMap<uint64_t>(map_value, kCDCSDKActiveTime));
    if (active_time_result) {
      entry->active_time = *active_time_result;
    }

    auto safe_time_result =
        VERIFY_PARSE_COLUMN(GetIntValueFromMap<uint64_t>(map_value, kCDCSDKSafeTime));
    if (safe_time_result) {
      entry->cdc_sdk_safe_time = *safe_time_result;
    }

    entry->snapshot_key = GetValueFromMap(map_value, kCDCSDKSnapshotKey);

    auto confirmed_flush_result =
        VERIFY_PARSE_COLUMN(GetIntValueFromMap<uint64_t>(map_value, kCDCSDKConfirmedFlushLSN));
    if (confirmed_flush_result) {
      entry->confirmed_flush_lsn = *confirmed_flush_result;
    }

    auto restart_lsn_result =
        VERIFY_PARSE_COLUMN(GetIntValueFromMap<uint64_t>(map_value, kCDCSDKRestartLSN));
    if (restart_lsn_result) {
      entry->restart_lsn = *restart_lsn_result;
    }

    auto xmin_result = VERIFY_PARSE_COLUMN(GetUInt32ValueFromMap(map_value, kCDCSDKXmin));
    if (xmin_result) {
      entry->xmin = *xmin_result;
    }

    auto record_id_commit_time_result =
        VERIFY_PARSE_COLUMN(GetIntValueFromMap<uint64_t>(map_value, kCDCSDKRecordIdCommitTime));
    if (record_id_commit_time_result) {
      entry->record_id_commit_time = *record_id_commit_time_result;
    }

    auto last_pub_refresh_time_result =
        VERIFY_PARSE_COLUMN(GetIntValueFromMap<uint64_t>(map_value, kCDCSDKLastPubRefreshTime));
    if (last_pub_refresh_time_result) {
      entry->last_pub_refresh_time = *last_pub_refresh_time_result;
    }

    auto active_pid_result =
        VERIFY_PARSE_COLUMN(GetIntValueFromMap<uint64_t>(map_value, kCDCSDKActivePid));
    if (active_pid_result) {
      entry->active_pid = *active_pid_result;
    }

    entry->vwal_instance_id = GetValueFromMap(map_value, kCDCSDKVWALInstanceId);

    entry->slot_host_tserver = GetValueFromMap(map_value, kCdcTableSlotHostTserver);

    entry->slot_pg_stats = GetValueFromMap(map_value, kCdcTableSlotPgStats);

    for (const auto& [key, field] :
         {std::pair{kCdcTableSlotLastSentTime, &entry->slot_last_sent_time},
          std::pair{kCdcTableSlotChangeEventCount, &entry->slot_change_event_count},
          std::pair{kCdcTableSlotTrafficSent, &entry->slot_traffic_sent}}) {
      auto value = VERIFY_PARSE_COLUMN(GetIntValueFromMap<uint64_t>(map_value, key));
      if (value) {
        *field = *value;
      }
    }

    entry->pub_refresh_times = GetValueFromMap(map_value, kCDCSDKPubRefreshTimes);

    entry->last_decided_pub_refresh_time =
        GetValueFromMap(map_value, kCDCSDKLastDecidedPubRefreshTime);

    auto start_hash_range_result =
        VERIFY_PARSE_COLUMN(GetUInt32ValueFromMap(map_value, kCDCSDKStartHashRange));
    if (start_hash_range_result) {
      entry->start_hash_range = *start_hash_range_result;
    }

    auto end_hash_range_result =
        VERIFY_PARSE_COLUMN(GetUInt32ValueFromMap(map_value, kCDCSDKEndHashRange));
    if (end_hash_range_result) {
      entry->end_hash_range = *end_hash_range_result;
    }
  }

  return Status::OK();
}

Result<CDCStateTableEntry> DeserializeRow(
    const qlexpr::QLRow& row, const std::vector<std::string>& columns) {
  DCHECK_GE(columns.size(), 2);
  auto key = VERIFY_RESULT(CDCStateTableKey::FromString(
      row.column(kCdcTabletIdIdx).string_value(), row.column(kCdcStreamIdIdx).string_value()));

  CDCStateTableEntry entry(std::move(key));

  for (size_t i = 2; i < columns.size(); i++) {
    RETURN_NOT_OK(DeserializeColumn(row.column(i), columns[i], &entry));
  }
  return entry;
}

class FlushCallbackState {
 public:
  FlushCallbackState() : callback_done(false) {}

  static std::shared_ptr<FlushCallbackState> Create() {
    return std::make_shared<FlushCallbackState>();
  }

  void CallbackDone(client::FlushStatus&& other, const ShutDownState& shutdown) {
    flush_status = std::move(other);
    shutdown.UpdateAndBroadcast(callback_done);
  }

  Status GetStatus() { return flush_status.status; }

  Status WaitForCallbackOrShutdown(const ShutDownState& shutdown) {
    return shutdown.WaitForShutdownOr(callback_done);
  }

 private:
  bool callback_done;
  client::FlushStatus flush_status;
};
}  // namespace

CDCStateTable::CDCStateTable(std::shared_future<client::YBClient*> client_future)
    : client_future_(std::move(client_future)), shutdown_(std::make_shared<ShutDownState>()) {
  CHECK(client_future_.valid());
}

std::string CDCStateTableKey::ToString() const {
  return Format(
      "TabletId: $0, StreamId: $1 $2", tablet_id, stream_id,
      colocated_table_id.empty() ? "" : Format(", ColocatedTableId: $0", colocated_table_id));
}

std::string CDCStateTableKey::CompositeStreamId() const {
  if (colocated_table_id.empty()) {
    return stream_id.ToString();
  }
  return Format("$0_$1", stream_id, colocated_table_id);
}

Result<CDCStateTableKey> CDCStateTableKey::FromString(
    const TabletId& tablet_id, const std::string& composite_stream_id) {
  auto composite_stream_id_parts = StringSplit(composite_stream_id, '_');
  SCHECK_LE(
      composite_stream_id_parts.size(), static_cast<uint32_t>(2), IllegalState,
      Format("Invalid stream id: $0", composite_stream_id));
  auto stream_id = VERIFY_RESULT(xrepl::StreamId::FromString(composite_stream_id_parts[0]));

  CDCStateTableKey key{
      tablet_id, std::move(stream_id),
      composite_stream_id_parts.size() == 2 ? std::move(composite_stream_id_parts[1]) : ""};

  return key;
}

std::string CDCStateTableEntry::ToString() const {
  std::string result = key.ToString();
  if (checkpoint) {
    result += Format(", Checkpoint: $0", *checkpoint);
  }
  if (last_replication_time) {
    result += Format(", LastReplicationTime: $0", *last_replication_time);
  }
  if (active_time) {
    result += Format(", ActiveTime: $0", *active_time);
  }
  if (cdc_sdk_safe_time) {
    result += Format(", CdcSdkSafeTime: $0", *cdc_sdk_safe_time);
  }
  if (snapshot_key) {
    result += Format(", SnapshotKey: $0", *snapshot_key);
  }
  if (confirmed_flush_lsn) {
    result += Format(", ConfirmedFlushLSN: $0", *confirmed_flush_lsn);
  }
  if (restart_lsn) {
    result += Format(", RestartLSN: $0", *restart_lsn);
  }

  if (xmin) {
    result += Format(", Xmin: $0", *xmin);
  }

  if (record_id_commit_time) {
    result += Format(", RecordIdCommitTime: $0", *record_id_commit_time);
  }

  if (last_pub_refresh_time) {
    result += Format(", LastPubRefreshTime: $0", *last_pub_refresh_time);
  }

  if (pub_refresh_times) {
    result += Format(", PubRefreshTimes: $0", *pub_refresh_times);
  }

  if (last_decided_pub_refresh_time) {
    result += Format(", LastDecidedPubRefreshTime: $0", *last_decided_pub_refresh_time);
  }

  if (start_hash_range) {
    result += Format(", StartHashRange: $0", *start_hash_range);
  }

  if (end_hash_range) {
    result += Format(", EndHashRange: $0", *end_hash_range);
  }

  if (active_pid) {
    result += Format(", ActivePid: $0", *active_pid);
  }

  if (vwal_instance_id) {
    result += Format(", VWALInstanceId: $0", *vwal_instance_id);
  }

  if (slot_host_tserver) {
    result += Format(", SlotHostTserver: $0", *slot_host_tserver);
  }

  if (slot_last_sent_time) {
    result += Format(", SlotLastSentTime: $0", *slot_last_sent_time);
  }

  if (slot_change_event_count) {
    result += Format(", SlotChangeEventCount: $0", *slot_change_event_count);
  }

  if (slot_traffic_sent) {
    result += Format(", SlotTrafficSent: $0", *slot_traffic_sent);
  }

  if (slot_pg_stats) {
    result += Format(", SlotPgStats: $0", *slot_pg_stats);
  }

  return result;
}

const std::string& CDCStateTable::GetNamespaceName() {
  return kCdcStateYBTableName.namespace_name();
}
const std::string& CDCStateTable::GetTableName() { return kCdcStateYBTableName.table_name(); }

Result<master::CreateTableRequestPB> CDCStateTable::GenerateCreateCdcStateTableRequest() {
  master::CreateTableRequestPB req;
  req.set_name(GetTableName());
  req.mutable_namespace_()->set_name(GetNamespaceName());
  req.set_table_type(TableType::YQL_TABLE_TYPE);

  client::YBSchemaBuilder schema_builder;
  schema_builder.AddColumn(kCdcTabletId)->HashPrimaryKey()->Type(DataType::STRING);
  schema_builder.AddColumn(kCdcStreamId)->PrimaryKey()->Type(DataType::STRING);
  schema_builder.AddColumn(kCdcCheckpoint)->Type(DataType::STRING);
  schema_builder.AddColumn(kCdcData)
      ->Type(QLType::CreateTypeMap(DataType::STRING, DataType::STRING));
  schema_builder.AddColumn(kCdcLastReplicationTime)->Type(DataType::TIMESTAMP);

  client::YBSchema yb_schema;
  RETURN_NOT_OK(schema_builder.Build(&yb_schema));

  auto schema = yb::client::internal::GetSchema(yb_schema);
  SchemaToPB(schema, req.mutable_schema());
  // Explicitly set the number tablets if the corresponding flag is set, otherwise
  // CreateTable will use the same defaults as for regular tables.
  if (FLAGS_cdc_state_table_num_tablets > 0) {
    req.mutable_schema()->mutable_table_properties()->set_num_tablets(
        FLAGS_cdc_state_table_num_tablets);
  }

  return req;
}

Status CDCStateTable::WaitForCreateTableToFinishWithCache() {
  if (!created_) {
    RETURN_NOT_OK(WaitForCreateTableToFinishWithoutCache());
    created_ = true;
  }
  return Status::OK();
}

Result<client::YBClient&> CDCStateTable::client() {
  auto* client = client_future_.get();
  SCHECK(client, ShutdownInProgress, "YB client is not available");
  return *client;
}

Status CDCStateTable::WaitForCreateTableToFinishWithoutCache() {
  return VERIFY_RESULT_REF(client()).WaitForCreateTableToFinish(kCdcStateYBTableName);
}

Result<std::shared_ptr<client::TableHandle>> CDCStateTable::OpenTable() {
  auto& c = VERIFY_RESULT_REF(client());
  auto cdc_table = std::make_shared<client::TableHandle>();
  RETURN_NOT_OK(cdc_table->Open(kCdcStateYBTableName, &c));
  table_opened_.store(true, std::memory_order_release);
  return cdc_table;
}

Result<std::shared_ptr<client::TableHandle>> CDCStateTable::GetTable() {
  bool use_cache = FLAGS_enable_cdc_state_table_caching;
  if (!use_cache) {
    RETURN_NOT_OK(WaitForCreateTableToFinishWithoutCache());
    return OpenTable();
  }

  {
    SharedLock sl(mutex_);
    if (cdc_table_) {
      return cdc_table_;
    }
  }

  std::lock_guard l(mutex_);
  if (!cdc_table_) {
    RETURN_NOT_OK(WaitForCreateTableToFinishWithCache());
    cdc_table_ = VERIFY_RESULT(OpenTable());
  }
  return cdc_table_;
}

Result<std::shared_ptr<client::YBSession>> CDCStateTable::MakeSession() {
  auto& c = VERIFY_RESULT_REF(client());
  return c.NewSession(c.default_rpc_timeout());
}

template <class CDCEntry>
Status CDCStateTable::WriteEntriesAsync(
    const std::vector<CDCEntry>& entries, QLWriteRequestPB::QLStmtType statement_type,
    StdStatusCallback callback, QLOperator condition_op, const bool replace_full_map,
    const std::vector<std::string>& keys_to_delete,
    const std::vector<DataEntryCondition>& data_entry_conditions) {
  if (entries.empty()) {
    callback(Status::OK());
    return Status::OK();
  }

  auto cdc_table = VERIFY_RESULT(GetTable());
  auto session = VERIFY_RESULT(MakeSession());

  std::vector<client::YBOperationPtr> ops;
  ops.reserve(entries.size() * 2);
  for (const auto& entry : entries) {
    const auto op = cdc_table->NewWriteOp(session->arena(), statement_type);
    auto* const req = op->mutable_request();

    SerializeEntry(entry, cdc_table.get(), req, replace_full_map);

    if (!data_entry_conditions.empty()) {
      auto* condition = req->mutable_if_expr()->mutable_condition();
      condition->set_op(QL_OP_AND);
      if (condition_op != QL_OP_NOOP) {
        condition->add_operands()->mutable_condition()->set_op(condition_op);
      }
      for (const auto& data_entry_condition : data_entry_conditions) {
        AddDataEntryCondition(cdc_table.get(), data_entry_condition, condition);
      }
      // The condition is evaluated on the columns that the write reads.
      req->mutable_column_refs()->add_ids(cdc_table->ColumnId(kCdcData));
    } else if (condition_op != QL_OP_NOOP) {
      auto* condition = req->mutable_if_expr()->mutable_condition();
      condition->set_op(condition_op);
    }

    ops.push_back(std::move(op));
  }

  if (!replace_full_map && !keys_to_delete.empty()) {
    if constexpr (std::is_same<CDCEntry, CDCStateTableEntry>::value) {
      for (const auto& entry : entries) {
        const auto op = cdc_table->NewWriteOp(session->arena(), QLWriteRequestPB::QL_STMT_DELETE);
        auto* const req = op->mutable_request();

        SerializeEntry(entry.key, cdc_table.get(), req);

        for (const auto& key : keys_to_delete) {
          client::UpdateMapRemoveKey(req, cdc_table->ColumnId(kCdcData), key);
        }

        ops.push_back(std::move(op));
      }
    }
  }

  session->Apply(std::move(ops));
  session->FlushAsync([session_holder = session,
                       callback = std::move(callback)](client::FlushStatus* flush_status) mutable {
    for (auto& error : flush_status->errors) {
      LOG_WITH_FUNC(WARNING) << "Flush of operation " << error->failed_op().ToString()
                             << " failed: " << error->status();
    }
    session_holder = {};
    callback(std::move(flush_status->status));
  });
  return Status::OK();
}

template <class CDCEntry>
Status CDCStateTable::WriteEntries(
    const std::vector<CDCEntry>& entries, QLWriteRequestPB::QLStmtType statement_type,
    QLOperator condition_op, const bool replace_full_map,
    const std::vector<std::string>& keys_to_delete,
    const std::vector<DataEntryCondition>& data_entry_conditions, CoarseTimePoint deadline) {
  // TODO(async_flush): https://github.com/yugabyte/yugabyte-db/issues/12173
  // The callback holds a weak reference, so returning on an error or at the deadline without
  // waiting is safe even if the callback runs later.
  auto sync = std::make_shared<Synchronizer>();
  RETURN_NOT_OK(WriteEntriesAsync<CDCEntry>(
      entries, statement_type, Synchronizer::AsStdStatusCallback(sync), condition_op,
      replace_full_map, keys_to_delete, data_entry_conditions));
  // CoarseTimePoint::max() maps to the steady time point max(), which waits without a limit.
  return sync->WaitUntil(ToSteady(deadline));
}

Status CDCStateTable::InsertEntriesAsync(
    const std::vector<CDCStateTableEntry>& entries, StdStatusCallback callback) {
  VLOG_WITH_FUNC(1) << yb::ToString(entries);
  return WriteEntriesAsync(
      entries, QLWriteRequestPB::QL_STMT_INSERT, std::move(callback), QL_OP_NOT_EXISTS,
      /*replace_full_map=*/true);
}

Status CDCStateTable::InsertEntries(
    const std::vector<CDCStateTableEntry>& entries) {
  VLOG_WITH_FUNC(1) << yb::ToString(entries);
  // TODO(async_flush): https://github.com/yugabyte/yugabyte-db/issues/12173
  auto sync = std::make_shared<Synchronizer>();
  RETURN_NOT_OK(InsertEntriesAsync(entries, Synchronizer::AsStdStatusCallback(sync)));
  return sync->Wait();
}

Status CDCStateTable::UpdateEntries(
    const std::vector<CDCStateTableEntry>& entries, const bool replace_full_map,
    const std::vector<std::string>& keys_to_delete, CoarseTimePoint deadline) {
  VLOG_WITH_FUNC(1) << yb::ToString(entries);
  return WriteEntries(
      entries, QLWriteRequestPB::QL_STMT_UPDATE, QL_OP_EXISTS, replace_full_map, keys_to_delete,
      /*data_entry_conditions=*/{}, deadline);
}

Status CDCStateTable::FlushAndWait(client::YBSession& session) {
  auto callback_state = FlushCallbackState::Create();
  session.FlushAsync(
      [callback_state, local_shutdown = shutdown_](client::FlushStatus* flush_status) {
        callback_state->CallbackDone(std::move(*flush_status), *local_shutdown);
      });
  RETURN_NOT_OK(callback_state->WaitForCallbackOrShutdown(*shutdown_));
  return callback_state->GetStatus();
}

Result<uint64_t> CDCStateTable::AdvanceSlotPosition(
    const xrepl::StreamId& stream_id, uint64_t restart_lsn, uint64_t confirmed_flush_lsn) {
  // A walsender acks one call at a time, but the slot can have had another walsender, possibly on
  // another tserver, whose call lands later. The slot's entry must not go back to it: the master
  // never moves the restart time of the internal stream of the CDC table back, so the history of
  // the sys catalog tablet from before that time can be gone, and the slot would resume there and
  // send the client changes it confirmed already. Hence a read, then a write conditional on what
  // was read, again if another write came in between.
  //
  // Each field moves forward on its own. A walsender that resumed from an older position can ack
  // a later restart time with a lower confirmed flush than the stored one, which the client of the
  // walsender before it confirmed. Taking that confirmed flush would have the next walsender send
  // those changes again.
  constexpr int kMaxAttempts = 10;
  const uint64_t acked_commit_time = restart_lsn - 1;
  const CDCStateTableKey key(kCDCSDKSlotEntryTabletId, stream_id);
  for (int attempt = 1;; ++attempt) {
    const auto stored = VERIFY_RESULT(TryFetchEntry(
        key, CDCStateTableEntrySelector().IncludeRecordIdCommitTime().IncludeConfirmedFlushLSN()));
    if (!stored) {
      // As an unconditional update does, which writes nothing either: the slot was dropped.
      VLOG(1) << "No entry for slot " << stream_id << " to ack restart_lsn " << restart_lsn
              << ", confirmed_flush_lsn " << confirmed_flush_lsn;
      return restart_lsn;
    }
    SCHECK_FORMAT(
        stored->record_id_commit_time && stored->confirmed_flush_lsn, IllegalState,
        "The entry of slot $0 has no position: $1", stream_id, stored->ToString());
    const auto stored_commit_time = *stored->record_id_commit_time;
    const auto stored_confirmed_flush_lsn = *stored->confirmed_flush_lsn;
    const auto commit_time = std::max(stored_commit_time, acked_commit_time);
    const auto flush_lsn = std::max(stored_confirmed_flush_lsn, confirmed_flush_lsn);
    if (commit_time == stored_commit_time && flush_lsn == stored_confirmed_flush_lsn) {
      VLOG(1) << "Keeping the position of slot " << stream_id << ", " << stored->ToString()
              << ", rather than restart_lsn " << restart_lsn << ", confirmed_flush_lsn "
              << confirmed_flush_lsn;
      // What an acked entry has as its restart_lsn. An entry never acked has 1 there, and its slot
      // also resumes after record_id_commit_time, which is the time of its consistent snapshot.
      return stored_commit_time + 1;
    }
    // Lets a test have another ack land between the read and the write.
    TEST_SYNC_POINT("CDCStateTable::AdvanceSlotPosition::BeforeWrite");
    CDCStateTableEntry entry(key);
    entry.record_id_commit_time = commit_time;
    entry.restart_lsn = commit_time + 1;
    entry.confirmed_flush_lsn = flush_lsn;
    if (VERIFY_RESULT(
            UpdateSlotEntryIfPositionIs(entry, stored_commit_time, stored_confirmed_flush_lsn))) {
      return *entry.restart_lsn;
    }
    SCHECK_LT(
        attempt, kMaxAttempts, TryAgain,
        Format("The entry of slot $0 kept changing while it was acked", stream_id));
  }
}

Result<bool> CDCStateTable::UpdateSlotEntryIfPositionIs(
    const CDCStateTableEntry& entry, uint64_t record_id_commit_time,
    uint64_t confirmed_flush_lsn) {
  VLOG_WITH_FUNC(1) << entry.ToString() << ", if its record_id_commit_time is "
                    << record_id_commit_time << " and its confirmed_flush_lsn is "
                    << confirmed_flush_lsn;
  auto cdc_table = VERIFY_RESULT(GetTable());
  auto session = VERIFY_RESULT(MakeSession());
  const auto op = cdc_table->NewWriteOp(session->arena(), QLWriteRequestPB::QL_STMT_UPDATE);
  auto* const req = op->mutable_request();
  SerializeEntry(entry, cdc_table.get(), req);

  // The map holds the numbers as decimal strings, so the condition compares the strings for
  // equality, which every writer formats the same way. An order comparison of strings would not be
  // an order of the numbers.
  const auto data_column_id = cdc_table->ColumnId(kCdcData);
  auto* const condition = req->mutable_if_expr()->mutable_condition();
  condition->set_op(QL_OP_AND);
  for (const auto& [key, value] :
       {std::pair{kCDCSDKRecordIdCommitTime, record_id_commit_time},
        std::pair{kCDCSDKConfirmedFlushLSN, confirmed_flush_lsn}}) {
    auto* const equal = condition->add_operands()->mutable_condition();
    equal->set_op(QL_OP_EQUAL);
    auto* const element = equal->add_operands()->mutable_subscripted_col();
    element->set_column_id(data_column_id);
    SetStringValue(*element->add_subscript_args()->mutable_value(), key);
    SetStringValue(*equal->add_operands()->mutable_value(), AsString(value));
  }
  // The condition reads the map of the stored row.
  req->mutable_column_refs()->add_ids(data_column_id);

  session->Apply(op);
  RETURN_NOT_OK(FlushAndWait(*session));
  return op->response().applied();
}

Status CDCStateTable::UpsertEntries(
    const std::vector<CDCStateTableEntry>& entries, const bool replace_full_map,
    const std::vector<std::string>& keys_to_delete) {
  VLOG_WITH_FUNC(1) << yb::ToString(entries);
  return WriteEntries(
      entries, QLWriteRequestPB::QL_STMT_UPDATE, QL_OP_NOOP, replace_full_map, keys_to_delete);
}

Status CDCStateTable::UpdateEntriesIfDataEntriesEqual(
    const std::vector<CDCStateTableEntry>& entries,
    const std::vector<DataEntryCondition>& data_entry_conditions) {
  VLOG_WITH_FUNC(1) << AsString(entries) << ", data_entry_conditions: "
                    << AsString(data_entry_conditions);
  return WriteEntries(
      entries, QLWriteRequestPB::QL_STMT_UPDATE, QL_OP_EXISTS, /*replace_full_map=*/false,
      /*keys_to_delete=*/{}, data_entry_conditions);
}

Status CDCStateTable::DeleteEntries(const std::vector<CDCStateTableKey>& entry_keys) {
  VLOG_WITH_FUNC(1) << yb::ToString(entry_keys);
  return WriteEntries(entry_keys, QLWriteRequestPB::QL_STMT_DELETE);
}

Result<CDCStateTableRange> CDCStateTable::GetTableRange(
    CDCStateTableEntrySelector&& field_filter, Status* iteration_status) {
  std::vector<std::string> columns;
  columns.emplace_back(kCdcTabletId);
  columns.emplace_back(kCdcStreamId);
  MoveCollection(&field_filter.columns_, &columns);
  VLOG_WITH_FUNC(1) << yb::ToString(columns);

  return CDCStateTableRange(VERIFY_RESULT(GetTable()), iteration_status, std::move(columns));
}

Result<CDCStateTableRange> CDCStateTable::GetTableRangeAsync(
    CDCStateTableEntrySelector&& field_filter, Status* iteration_status) {
  bool creation_in_progress = false;
  RETURN_NOT_OK(VERIFY_RESULT_REF(client()).IsCreateTableInProgress(
      kCdcStateYBTableName, &creation_in_progress));
  SCHECK(!creation_in_progress, Uninitialized, "CDC State Table creation is in progress");
  return GetTableRange(std::move(field_filter), iteration_status);
}

Result<bool> CDCStateTable::TableExists() {
  if (table_opened_.load(std::memory_order_acquire)) {
    return true;
  }
  return VERIFY_RESULT_REF(client()).TableExists(kCdcStateYBTableName);
}

Result<std::optional<CDCStateTableEntry>> CDCStateTable::TryFetchEntry(
    const CDCStateTableKey& key, CDCStateTableEntrySelector&& field_filter) {
  DCHECK(!key.tablet_id.empty() && key.stream_id);

  std::vector<std::string> columns;
  MoveCollection(&field_filter.columns_, &columns);

  VLOG_WITH_FUNC(1) << yb::ToString(key) << ", Columns: " << yb::ToString(columns);

  const auto kCdcStreamIdColumnId =
      narrow_cast<ColumnIdRep>(Schema::first_column_id() + kCdcStreamIdIdx);

  auto cdc_table = VERIFY_RESULT(GetTable());
  auto session = VERIFY_RESULT(MakeSession());

  const auto read_op = cdc_table->NewReadOp(session->arena());
  auto* const req_read = read_op->mutable_request();
  QLAddStringHashValue(req_read, key.tablet_id);
  QLSetStringCondition(
      req_read->mutable_where_expr()->mutable_condition(), kCdcStreamIdColumnId, QL_OP_EQUAL,
      key.CompositeStreamId());
  req_read->mutable_column_refs()->add_ids(kCdcStreamIdColumnId);

  cdc_table->AddColumns(columns, req_read);
  session->Apply(read_op);
  RETURN_NOT_OK(FlushAndWait(*session));
  auto row_block = ql::RowsResult(read_op.get()).GetRowBlock();
  if (row_block->row_count() == 0) {
    return std::nullopt;
  }

  SCHECK(
      row_block->row_count() == 1, IllegalState, "Multiple rows returned for key ", key.ToString());

  CDCStateTableEntry entry(key);
  for (size_t i = 0; i < columns.size(); i++) {
    RETURN_NOT_OK(DeserializeColumn(row_block->row(0).column(i), columns[i], &entry));
  }

  VLOG(1) << "TryFetchEntry row: " << entry.ToString();
  return entry;
}

void CDCStateTable::Shutdown() {
  shutdown_->SetShuttingDown();
}

bool ShutDownState::SetShuttingDown() {
  {
    std::lock_guard lock(mutex_);
    if (shutting_down_) {
      return false;
    }
    shutting_down_ = true;
  }
  cv_.Broadcast();
  return true;
}

Status ShutDownState::WaitForShutdownOr(bool& state) const {
  UniqueLock lock(mutex_);
  while (!shutting_down_ && !state) {
    cv_.Wait();
  }
  if (shutting_down_) {
    return STATUS(ShutdownInProgress, "Shutting down");
  }
  return Status::OK();
}

void ShutDownState::UpdateAndBroadcast(bool& var) const {
  {
    std::lock_guard lock(mutex_);
    var = true;
  }
  cv_.Broadcast();
}

Result<CDCStateTableEntry> CdcStateTableIterator::operator*() const {
  DCHECK(columns_);
  auto& row = client::TableIterator::operator*();
  auto entry = DeserializeRow(row, *columns_);

  VLOG(1) << "CDCStateTableRange row: "
          << (entry ? yb::ToString(*entry) : entry.status().ToString());
  return entry;
}

CDCStateTableEntrySelector&& CDCStateTableEntrySelector::IncludeCheckpoint() {
  columns_.insert(kCdcCheckpoint);
  return std::move(*this);
}
CDCStateTableEntrySelector&& CDCStateTableEntrySelector::IncludeLastReplicationTime() {
  columns_.insert(kCdcLastReplicationTime);
  return std::move(*this);
}
CDCStateTableEntrySelector&& CDCStateTableEntrySelector::IncludeData() {
  columns_.insert(kCdcData);
  return std::move(*this);
}

CDCStateTableEntrySelector&& CDCStateTableEntrySelector::IncludeAll() {
  return std::move(IncludeCheckpoint().IncludeLastReplicationTime().IncludeData());
}

CDCStateTableEntrySelector&& CDCStateTableEntrySelector::IncludeActiveTime() {
  return std::move(IncludeData());
}

CDCStateTableEntrySelector&& CDCStateTableEntrySelector::IncludeCDCSDKSafeTime() {
  return IncludeData();
}

CDCStateTableEntrySelector&& CDCStateTableEntrySelector::IncludeSnapshotKey() {
  return std::move(IncludeData());
}

CDCStateTableEntrySelector&& CDCStateTableEntrySelector::IncludeConfirmedFlushLSN() {
  return std::move(IncludeData());
}

CDCStateTableEntrySelector&& CDCStateTableEntrySelector::IncludeRestartLSN() {
  return std::move(IncludeData());
}

CDCStateTableEntrySelector&& CDCStateTableEntrySelector::IncludeXmin() {
  return std::move(IncludeData());
}

CDCStateTableEntrySelector&& CDCStateTableEntrySelector::IncludeRecordIdCommitTime() {
  return std::move(IncludeData());
}

CDCStateTableEntrySelector&& CDCStateTableEntrySelector::IncludeLastPubRefreshTime() {
  return std::move(IncludeData());
}

CDCStateTableEntrySelector&& CDCStateTableEntrySelector::IncludePubRefreshTimes() {
  return std::move(IncludeData());
}

CDCStateTableEntrySelector&& CDCStateTableEntrySelector::IncludeLastDecidedPubRefreshTime() {
  return std::move(IncludeData());
}

CDCStateTableEntrySelector&& CDCStateTableEntrySelector::IncludeStartHashRange() {
  return std::move(IncludeData());
}

CDCStateTableEntrySelector&& CDCStateTableEntrySelector::IncludeEndHashRange() {
  return std::move(IncludeData());
}

CDCStateTableEntrySelector&& CDCStateTableEntrySelector::IncludeActivePid() {
  return std::move(IncludeData());
}

CDCStateTableRange::CDCStateTableRange(
    const std::shared_ptr<client::TableHandle>& table, Status* failure_status,
    std::vector<std::string>&& columns)
    : table_(table) {
  options_.columns = std::move(columns);

  options_.error_handler = [failure_status](const Status& status) {
    *failure_status = status.CloneAndPrepend(
        Format("Scan of table $0 failed", kCdcStateYBTableName.table_name()));
  };
}

}  // namespace yb::cdc
