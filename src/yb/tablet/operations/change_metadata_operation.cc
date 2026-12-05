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

#include "yb/tablet/operations/change_metadata_operation.h"

#include "yb/common/schema_pbutil.h"
#include "yb/common/schema.h"

#include "yb/consensus/consensus.messages.h"
#include "yb/consensus/consensus_round.h"
#include "yb/consensus/log.h"

#include "yb/tablet/tablet.h"
#include "yb/tablet/tablet_metadata.h"
#include "yb/tablet/tablet_peer.h"

#include "yb/tserver/tserver_error.h"

#include "yb/util/async_util.h"
#include "yb/util/debug-util.h"
#include "yb/util/flags/flag_tags.h"
#include "yb/util/logging.h"
#include "yb/util/status_format.h"
#include "yb/util/trace.h"

DEFINE_RUNTIME_bool(change_metadata_use_mvcc, true,
    "Whether a tablet leader marks the change metadata operations it creates for MVCC tracking. "
    "A replica that gets the mark keeps its safe time and history cutoff below such an operation "
    "until it applies it.");

DEFINE_test_flag(bool, ignore_apply_change_metadata_on_followers, false,
                 "Used in tests to ignore applying change metadata operation"
                 " on followers.");

DEFINE_test_flag(bool, fail_cdc_setting_retention_barriers_on_apply, false,
                 "Used in tests to fail setting retention barriers on apply of change metadata "
                 "operation.");

DECLARE_bool(TEST_invalidate_last_change_metadata_op);

namespace yb {
namespace tablet {

using google::protobuf::RepeatedPtrField;
using tserver::TabletServerErrorPB;

template <>
void RequestTraits<LWChangeMetadataRequestPB>::SetAllocatedRequest(
    consensus::LWReplicateMsg* replicate, LWChangeMetadataRequestPB* request) {
  replicate->ref_change_metadata_request(request);
}

template <>
LWChangeMetadataRequestPB* RequestTraits<LWChangeMetadataRequestPB>::MutableRequest(
    consensus::LWReplicateMsg* replicate) {
  return replicate->mutable_change_metadata_request();
}

ChangeMetadataOperation::ChangeMetadataOperation(
    TabletPtr tablet, log::Log* log, const LWChangeMetadataRequestPB* request)
    : ExclusiveSchemaOperation(std::move(tablet), request), log_(log) {
}

ChangeMetadataOperation::ChangeMetadataOperation(const LWChangeMetadataRequestPB* request)
    : ChangeMetadataOperation(nullptr, nullptr, request) {
}

ChangeMetadataOperation::~ChangeMetadataOperation() = default;

void ChangeMetadataOperation::SetIndexes(const RepeatedPtrField<IndexInfoPB>& indexes) {
  index_map_.FromPB(indexes);
}

LWChangeMetadataRequestPB* ChangeMetadataOperation::AllocateRequest(
    const ChangeMetadataRequestPB& source) {
  auto* request = ExclusiveSchemaOperation::AllocateRequest();
  request->CopyFrom(source);
  request->set_use_mvcc(FLAGS_change_metadata_use_mvcc);
  return request;
}

std::string ChangeMetadataOperation::ToString() const {
  return Format("ChangeMetadataOperation { hybrid_time: $0 schema: $1 request: $2 }",
                hybrid_time_even_if_unset(), schema(), request());
}

Status ChangeMetadataOperation::Prepare(IsLeaderSide is_leader_side) {
  TRACE("PREPARE CHANGE-METADATA: Starting");

  // Decode schema
  auto has_schema = request()->has_schema();
  if (has_schema) {
    schema_holder_ = std::make_unique<Schema>();
    Status s = SchemaFromPB(request()->schema().ToGoogleProtobuf(), schema_holder_.get());
    if (!s.ok()) {
      return s.CloneAndAddErrorCode(
          tserver::TabletServerError(TabletServerErrorPB::INVALID_SCHEMA));
    }
  }

  TabletPtr tablet = VERIFY_RESULT(tablet_safe());
  RETURN_NOT_OK(tablet->CreatePreparedChangeMetadata(
      this, schema_holder_.get(), is_leader_side));

  SetIndexes(ToRepeatedPtrField(request()->indexes()));

  TRACE("PREPARE CHANGE-METADATA: finished");
  return Status::OK();
}

Status ChangeMetadataOperation::Apply(int64_t leader_term, Status* complete_status) {
  if (PREDICT_FALSE(FLAGS_TEST_ignore_apply_change_metadata_on_followers) &&
      leader_term == OpId::kUnknownTerm) {
    LOG_WITH_PREFIX(INFO) << "Ignoring apply of change metadata ops on followers";
    return Status::OK();
  }

  TRACE("APPLY CHANGE-METADATA: Starting");

  TabletPtr tablet = VERIFY_RESULT(tablet_safe());
  log::Log* log = mutable_log();
  size_t num_operations = 0;

  // CDCSDK Create Stream Context
  if (request()->has_retention_requester_id()) {
    RETURN_NOT_OK(ProcessCDCSDKCreateStreamContext(complete_status));
  }

  if (request()->has_wal_retention_secs()) {
    // We don't consider wal retention changes as another operation because this value is always
    // sent together with the schema, as long as it has been changed in the master's sys-catalog.
    auto s = tablet->AlterWalRetentionSecs(this);
    if (s.ok()) {
      log->set_wal_retention_secs(request()->wal_retention_secs());
    } else {
      LOG(WARNING) << "T " << tablet->tablet_id() << " Unable to alter wal retention secs: " << s;
    }
  }

  // Only perform one operation.
  enum MetadataChange {
    NONE,
    SCHEMA,
    ADD_TABLE,
    REMOVE_TABLE,
    BACKFILL_DONE,
    ADD_MULTIPLE_TABLES,
    NON_CONCURRENT_INDEX_DONE,
    INDEX_BACKFILL_ORDERING_GENERATION,
  };

  MetadataChange metadata_change = MetadataChange::NONE;
  bool request_has_newer_schema = false;
  SchemaVersion current_schema_version = std::numeric_limits<SchemaVersion>::max();
  if (request()->has_schema()) {
    const auto& schema = request()->schema();
    metadata_change = MetadataChange::SCHEMA;
    // The table could have been removed by an earlier op, e.g. hidden table cleanup after PITR
    // racing with a heartbeat-triggered alter. Same lookup as Tablet::AlterSchema.
    auto table_info = tablet->metadata()->GetTableInfo(
        request()->has_alter_table_id() ? request()->alter_table_id().ToBuffer() : "");
    if (!table_info.ok()) {
      if (!table_info.status().IsNotFound()) {
        return table_info.status();
      }
      LOG_WITH_PREFIX(WARNING) << "Skipping alter of removed table: " << table_info.status();
      return Status::OK();
    }
    if (schema.has_colocated_table_id()) {
      switch (schema.colocated_table_id().value_case()) {
        case ColocatedTableIdentifierPB::kCotableId: {
          auto uuid = VERIFY_RESULT(Uuid::FromSlice(schema.colocated_table_id().cotable_id()));
          current_schema_version = VERIFY_RESULT(tablet->metadata()->schema_version(uuid));
          break;
        }
        case ColocatedTableIdentifierPB::kColocationId:
          current_schema_version = VERIFY_RESULT(tablet->metadata()->schema_version(
              schema.colocated_table_id().colocation_id()));
          break;
        case ColocatedTableIdentifierPB::VALUE_NOT_SET:
          // Not set means we should use the parent table schema version.
          current_schema_version = tablet->metadata()->primary_table_schema_version();
          break;
      }
    } else {
      current_schema_version = tablet->metadata()->primary_table_schema_version();
    }
    request_has_newer_schema = current_schema_version < schema_version();
    if (request_has_newer_schema) {
      ++num_operations;
    }
  }

  if (request()->has_add_table()) {
    metadata_change = MetadataChange::NONE;
    if (++num_operations == 1) {
      metadata_change = MetadataChange::ADD_TABLE;
    }
  }

  if (request()->has_remove_table_id()) {
    metadata_change = MetadataChange::NONE;
    if (++num_operations == 1) {
      metadata_change = MetadataChange::REMOVE_TABLE;
    }
  }

  if (request()->has_mark_backfill_done()) {
    metadata_change = MetadataChange::NONE;
    if (++num_operations == 1) {
      metadata_change = MetadataChange::BACKFILL_DONE;
    }
  }

  if (request()->has_mark_non_concurrent_index_done()) {
    metadata_change = MetadataChange::NONE;
    if (++num_operations == 1) {
      metadata_change = MetadataChange::NON_CONCURRENT_INDEX_DONE;
    }
  }

  if (!request()->add_multiple_tables().empty()) {
    metadata_change = MetadataChange::NONE;
    if (++num_operations == 1) {
      metadata_change = MetadataChange::ADD_MULTIPLE_TABLES;
    }
  }

  if (request()->has_index_backfill_ordering_generation()) {
    metadata_change = MetadataChange::NONE;
    if (++num_operations == 1) {
      metadata_change = MetadataChange::INDEX_BACKFILL_ORDERING_GENERATION;
    }
  }

  // Get the op id corresponding to this raft op.
  const OpId id = op_id();

  switch (metadata_change) {
    case MetadataChange::NONE:
      return STATUS_FORMAT(
          InvalidArgument, "Wrong number of operations in Change Metadata Operation: $0",
          num_operations);
    case MetadataChange::SCHEMA:
      if (!request_has_newer_schema) {
        LOG_WITH_PREFIX(INFO)
            << "Already running schema version " << current_schema_version
            << " got alter request for version " << schema_version();
        break;
      }
      DCHECK_EQ(1, num_operations) << "Invalid number of change metadata operations: "
                                   << num_operations;
      RETURN_NOT_OK(tablet->AlterSchema(this));
      log->SetSchemaForNextLogSegment(*DCHECK_NOTNULL(schema()), schema_version());
      break;
    case MetadataChange::ADD_TABLE:
      DCHECK_EQ(1, num_operations) << "Invalid number of change metadata operations: "
                                   << num_operations;
      RETURN_NOT_OK(tablet->AddTable(request()->add_table().ToGoogleProtobuf(), id, hybrid_time()));
      break;
    case MetadataChange::REMOVE_TABLE:
      DCHECK_EQ(1, num_operations) << "Invalid number of change metadata operations: "
                                   << num_operations;
      RETURN_NOT_OK(tablet->RemoveTable(request()->remove_table_id().ToBuffer(), id));
      break;
    // For BACKFILL_DONE and NON_CONCURRENT_INDEX_DONE, the index table could have been removed by
    // an earlier op, e.g. a DROP INDEX on a colocated table racing with the master's RPC. Nothing
    // is left to update then, and failing a replicated op is fatal, so skip it.
    case MetadataChange::BACKFILL_DONE: {
      DCHECK_EQ(1, num_operations) << "Invalid number of change metadata operations: "
                                   << num_operations;
      auto status = tablet->MarkBackfillDone(
          id, request()->backfill_done_table_id().ToBuffer(), request()->birth_time());
      if (status.IsNotFound()) {
        LOG_WITH_PREFIX(WARNING) << "Skipping backfill done of removed table: " << status;
        break;
      }
      RETURN_NOT_OK(status);
      break;
    }
    case MetadataChange::NON_CONCURRENT_INDEX_DONE: {
      DCHECK_EQ(1, num_operations) << "Invalid number of change metadata operations: "
                                   << num_operations;
      auto status = tablet->MarkNonConcurrentIndexDone(
          id, request()->backfill_done_table_id().ToBuffer(), request()->birth_time());
      if (status.IsNotFound()) {
        LOG_WITH_PREFIX(WARNING) << "Skipping non-concurrent index done of removed table: "
                                 << status;
        break;
      }
      RETURN_NOT_OK(status);
      break;
    }
    case MetadataChange::ADD_MULTIPLE_TABLES:
      DCHECK_EQ(1, num_operations) << "Invalid number of change metadata operations: "
                                   << num_operations;
      RETURN_NOT_OK(tablet->AddMultipleTables(request()->add_multiple_tables(), id, hybrid_time()));
      break;
    case MetadataChange::INDEX_BACKFILL_ORDERING_GENERATION: {
      DCHECK_EQ(1, num_operations) << "Invalid number of change metadata operations: "
                                   << num_operations;
      const auto& generation_op = request()->index_backfill_ordering_generation();
      RETURN_NOT_OK(tablet->UpdateIndexBackfillOrderingGeneration(
          id, generation_op.table_id().ToBuffer(),
          ActivateGeneration(generation_op.activate()),
          HybridTime::FromPB(generation_op.retention_barrier_ht()),
          HybridTime::FromPB(generation_op.backfill_read_ht()),
          generation_op.write_id_floor_version()));
      break;
    }
  }

  // Now that all of the changes have been applied and the commit is durable
  // make the changes visible to readers.
  TRACE("AlterSchemaCommitCallback: making alter schema visible");
  return Status::OK();
}

Status ChangeMetadataOperation::DoReplicated(int64_t leader_term, Status* complete_status) {
  return Apply(leader_term, complete_status);
}

Status ChangeMetadataOperation::DoAborted(const Status& status) {
  TRACE("AlterSchemaCommitCallback: transaction aborted");
  return status;
}

// CDCSDK Create Stream Context
Status ChangeMetadataOperation::ProcessCDCSDKCreateStreamContext(Status* complete_status) {
  if (PREDICT_FALSE(FLAGS_TEST_fail_cdc_setting_retention_barriers_on_apply)) {
    *complete_status =
        STATUS_FORMAT(InternalError, "Setting retention barriers on tablet for CDC failed.");
    return Status::OK();
  }

  TabletPtr tablet = VERIFY_RESULT(tablet_safe());
  log::Log* log = mutable_log();

  // Set WAL/Intents/History Retention Barriers
  LOG(INFO) << tablet->LogPrefix()
            << "Setting all retention barriers for stream "
            << request()->retention_requester_id() << "."
            << " Setting WAL cdc_min_replicated_index at most to " << op_id().index;

  if (log->cdc_min_replicated_index() > op_id().index) {
    log->set_cdc_min_replicated_index(op_id().index);
  }

  // Intent Retention and History Retention
  LOG(INFO) << tablet->LogPrefix()
            << "Blocking Intents GC at least from " << op_id();

  auto require_history_cutoff =
      request()->has_cdc_sdk_require_history_cutoff() &&
      request()->cdc_sdk_require_history_cutoff() &&
      has_hybrid_time();

  auto history_cutoff_time = HybridTime::kMin;
  if (require_history_cutoff) {
    history_cutoff_time = hybrid_time();
    // History retention barrier also needs to be set
    LOG(INFO) << tablet->LogPrefix()
              << "History retention barrier to be set at most at " << history_cutoff_time;
  }

  return tablet->SetAllInitialCDCSDKRetentionBarriers(
      log, op_id(), history_cutoff_time, require_history_cutoff);
}

Status SyncReplicateChangeMetadataOperation(
    const ChangeMetadataRequestPB* req,
    TabletPeer* tablet_peer,
    int64_t term) {
  auto operation = std::make_unique<ChangeMetadataOperation>(
      VERIFY_RESULT(tablet_peer->shared_tablet()), tablet_peer->log());
  operation->AllocateRequest(*req);

  Synchronizer synchronizer;

  operation->set_completion_callback(synchronizer.AsStdStatusCallback());

  tablet_peer->Submit(std::move(operation), term);

  return synchronizer.Wait();
}

}  // namespace tablet
}  // namespace yb
