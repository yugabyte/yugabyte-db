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

#include "yb/cdc/cdc_producer.h"
#include "yb/cdc/cdc_service.pb.h"
#include "yb/cdc/xrepl_stream_metadata.h"

#include "yb/common/transaction.h"
#include "yb/common/wire_protocol.h"

#include "yb/consensus/consensus.messages.h"
#include "yb/consensus/log_cache.h"
#include "yb/consensus/raft_consensus.h"
#include "yb/consensus/replicate_msgs_holder.h"

#include "yb/dockv/doc_key.h"
#include "yb/dockv/primitive_value.h"
#include "yb/dockv/value.h"
#include "yb/dockv/value_type.h"

#include "yb/gutil/stl_util.h"

#include "yb/tablet/tablet.h"
#include "yb/tablet/tablet_metadata.h"
#include "yb/tablet/tablet_peer.h"
#include "yb/tablet/transaction_participant.h"

#include "yb/util/debug.h"
#include "yb/util/flags.h"

DEPRECATE_FLAG(int32, cdc_transaction_timeout_ms, "05_2021");
DEPRECATE_FLAG(bool, cdc_enable_replicate_intents, "05_2021");

DEFINE_test_flag(bool, xcluster_simulate_have_more_records, false,
                 "Whether GetChanges should indicate that it has more records for safe time "
                 "calculation.");

DEFINE_test_flag(bool, xcluster_skip_meta_ops, false,
                 "Whether GetChanges should skip processing meta operations ");

DEFINE_RUNTIME_uint32(xcluster_consistent_wal_safe_time_frequency_ms, 250,
                      "Frequency in milliseconds at which apply safe time is computed.");

DEFINE_RUNTIME_AUTO_bool(xcluster_enable_subtxn_abort_propagation, kExternal, false, true,
    "Enable including information about which subtransactions aborted in CDC changes");

DEFINE_test_flag(int32, xcluster_producer_modify_sent_apply_safe_time_ms, 0,
    "If set, will modify the apply safe time by this many milliseconds.");

namespace yb::cdc {

using namespace std::chrono_literals;
using consensus::ReplicateMsgPtr;
using consensus::ReplicateMsgs;
using dockv::PrimitiveValue;
using tablet::TransactionParticipant;

namespace {

struct XClusterRecordsContext {
  const tablet::TabletPeer& tablet_peer;
  std::optional<uint32_t> db_oid_to_get_sequences_for;
  bool include_subtransactions = false;
  UpdateOnSplitOpFunc update_on_split_op_func;
};

struct XClusterRecordsResult {
  OpId last_op_id;
  HybridTime last_hybrid_time;
  bool stopped_at_change_metadata = false;
};

Result<bool> ShouldReplicateKey(
    const dockv::SubDocKey& decoded_key, std::optional<uint32_t> db_oid_to_get_sequences_for) {
  if (!db_oid_to_get_sequences_for) {
    return true;
  }

  auto hashed_group = decoded_key.doc_key().hashed_group();
  SCHECK_EQ(
      hashed_group.size(), 2, IllegalState,
      "sequences_data expected to have two primary hash columns");
  SCHECK(
      hashed_group[0].IsInt64(), IllegalState,
      "sequences_data expected to have first primary column of type Int64; actual type: $0",
      hashed_group[0].type());
  return hashed_group[0].GetInt64() == *db_oid_to_get_sequences_for;
}

Status PopulateWriteRecord(
    const XClusterRecordsContext& context, const consensus::LWReplicateMsg& msg,
    google::protobuf::RepeatedPtrField<CDCRecordPB>* records) {
  const auto& batch = msg.write().write_batch();
  auto tablet = VERIFY_RESULT(context.tablet_peer.shared_tablet());
  // Write batch may contain records from different rows.
  // For xCluster, we need to split the batch into 1 CDC record per row of the table.
  // We'll use DocDB key hash to identify the records that belong to the same row.
  //
  // For sequence_data tablets, we are going to skip pairs whose primary key refers to DB OIDs other
  // than the one we are supposed to be returning (db_oid_to_get_sequences_for).
  Slice prev_key;
  bool skipping_prev_key = false;  // Are we skipping primary keys matching prev_key?
  CDCRecordPB* record = nullptr;
  for (const auto& write_pair : batch.write_pairs()) {
    Slice key = write_pair.key();
    const auto key_size =
        VERIFY_RESULT(dockv::DocKey::EncodedSize(key, dockv::DocKeyPart::kWholeDocKey));

    Slice value_slice = write_pair.value();
    RETURN_NOT_OK(dockv::ValueControlFields::Decode(&value_slice));
    auto value_type = dockv::DecodeValueEntryType(value_slice);

    // Compare key hash with previously seen key hash to determine whether the write pair
    // is part of the same row or not.
    Slice primary_key(key.data(), key_size);
    if (skipping_prev_key && prev_key == primary_key) {
      continue;
    }
    if (prev_key != primary_key) {
      prev_key = primary_key;
      skipping_prev_key = false;
      Slice sub_doc_key = key;
      dockv::SubDocKey decoded_key;
      RETURN_NOT_OK(decoded_key.DecodeFrom(&sub_doc_key, dockv::HybridTimeRequired::kFalse));
      if (!VERIFY_RESULT(ShouldReplicateKey(decoded_key, context.db_oid_to_get_sequences_for))) {
        skipping_prev_key = true;
        continue;
      }

      // Write pair contains record for different row. Create a new CDCRecord in this case.
      record = records->Add();

      // For xCluster, populate serialized data from WAL, to avoid unnecessary deserializing on
      // producer and re-serializing on consumer.
      auto kv_pair = record->add_key();
      if (decoded_key.doc_key().has_hash()) {
        // TODO: is there another way of getting this? Perhaps using kUpToHashOrFirstRange?
        kv_pair->set_key(
            dockv::PartitionSchema::EncodeMultiColumnHashValue(decoded_key.doc_key().hash()));
      } else {
        kv_pair->set_key(decoded_key.doc_key().Encode().ToStringBuffer());
      }
      kv_pair->mutable_value()->set_binary_value(write_pair.key().ToBuffer());

      // Check whether operation is WRITE or DELETE.
      if (value_type == dockv::ValueEntryType::kTombstone && decoded_key.num_subkeys() == 0) {
        record->set_operation(CDCRecordPB::DELETE);
      } else {
        record->set_operation(CDCRecordPB::WRITE);
      }

      // Process intent records.
      record->set_time(msg.hybrid_time());
      if (msg.write().has_external_hybrid_time()) {
        record->set_external_hybrid_time(msg.write().external_hybrid_time());
      }
      if (batch.has_transaction()) {
        auto* transaction_state = record->mutable_transaction_state();
        transaction_state->set_transaction_id(batch.transaction().transaction_id().ToBuffer());
        transaction_state->add_tablets(context.tablet_peer.tablet_id());
        if (context.include_subtransactions && batch.subtransaction().has_subtransaction_id()) {
          record->set_subtransaction_id(batch.subtransaction().subtransaction_id());
        }
      }
    }

    DCHECK(record);
    auto kv_pair = record->add_changes();
    kv_pair->set_key(write_pair.key().ToBuffer());
    kv_pair->mutable_value()->set_binary_value(write_pair.value().ToBuffer());
  }

  if (record && batch.has_delete_vector_ids()) {
    record->set_delete_vector_ids(
        batch.delete_vector_ids().cdata(), batch.delete_vector_ids().size());
  }

  return Status::OK();
}

Status PopulateTransactionRecord(
    const XClusterRecordsContext& context, const consensus::LWReplicateMsg& msg,
    google::protobuf::RepeatedPtrField<CDCRecordPB>* records) {
  SCHECK(
      msg.has_transaction_state(), InvalidArgument,
      Format("Update transaction message requires transaction_state: $0", msg.ShortDebugString()));

  const auto& transaction_state = msg.transaction_state();
  if (transaction_state.status() != TransactionStatus::APPLYING) {
    // This is an unsupported transaction status.
    return Status::OK();
  }

  auto* record = records->Add();
  record->set_time(msg.hybrid_time());
  auto* txn_state = record->mutable_transaction_state();
  txn_state->set_transaction_id(transaction_state.transaction_id().ToBuffer());

  record->set_operation(CDCRecordPB::APPLY);
  txn_state->set_commit_hybrid_time(transaction_state.commit_hybrid_time());
  if (context.include_subtransactions) {
    auto aborted_subtransactions =
        VERIFY_RESULT(SubtxnSet::FromPB(transaction_state.aborted().set()));
    aborted_subtransactions.ToPB(txn_state->mutable_aborted()->mutable_set());
  }

  auto tablet = VERIFY_RESULT(context.tablet_peer.shared_tablet());
  tablet->metadata()->partition()->ToPB(record->mutable_partition());

  // The partition keys for a hash partitioned table are not encoded, whereas for a range
  // partitioned table, they are. Encoded keys are encoded in both these cases and provide a uniform
  // way to compare against the keys of any record.
  // The consumer will use this information to selectively APPLY only the intents that belong to our
  // key range. This is important, because in uneven tablet distributions, the consumer will receive
  // multiple APPLY records for the same transaction from multiple producer tablets.
  const auto key_bounds = VERIFY_RESULT(tablet->metadata()->MakeEncodedPartitionBounds());
  *record->mutable_encoded_start_key() = key_bounds.start_key.ToStringBuffer();
  *record->mutable_encoded_end_key() = key_bounds.end_key.ToStringBuffer();

  return Status::OK();
}

// Populate a CDCRecordPB for a tablet split operation.
Status PopulateSplitOpRecord(
    const XClusterRecordsContext& context, const consensus::LWReplicateMsg& msg,
    google::protobuf::RepeatedPtrField<CDCRecordPB>* records) {
  SCHECK(
      msg.has_split_request(), InvalidArgument,
      Format("Split op message requires split_request: $0", msg.ShortDebugString()));
  if (msg.split_request().tablet_id() != context.tablet_peer.tablet_id() ||
      !context.update_on_split_op_func) {
    return Status::OK();
  }

  // Only send split if it is our split, and if we can update the children tablet entries
  // in cdc_state table correctly (the reason for this check is that it is possible to
  // read our parent tablet splits).
  RETURN_NOT_OK(context.update_on_split_op_func(msg.ToGoogleProtobuf()));

  CDCRecordPB* record = records->Add();
  record->set_operation(CDCRecordPB::SPLIT_OP);
  record->set_time(msg.hybrid_time());
  msg.split_request().ToGoogleProtobuf(record->mutable_split_tablet_request());

  return Status::OK();
}

// Populate a CDCRecordPB for a Change Metadata operation. Returns true if the record was added and
// false if it can be skipped. If a record was added then further batch processing should not be
// done.
Result<bool> PopulateChangeMetadataRecord(
    const XClusterRecordsContext& context, const consensus::LWReplicateMsg& msg,
    google::protobuf::RepeatedPtrField<CDCRecordPB>* records) {
  if (FLAGS_TEST_xcluster_skip_meta_ops) {
    return false;
  }

  SCHECK(
      msg.has_change_metadata_request(), InvalidArgument,
      Format("Change Meta op message requires payload $0", msg.ShortDebugString()));

  if (msg.change_metadata_request().tablet_id() != context.tablet_peer.tablet_id()) {
    return false;
  }

  if (kIsDebug) {
    // Today the target skips CM ops that have a colocation id in a non-colocated tablet,
    // assuming they are for a vector index (XClusterOutputClient::ProcessChangeMetadataOp).
    const auto& colocated_table_id =
        msg.change_metadata_request().schema().colocated_table_id();
    auto metadata = context.tablet_peer.tablet_metadata();
    if (colocated_table_id.has_colocation_id() &&
        colocated_table_id.colocation_id() != kColocationIdNotSet && !metadata->colocated()) {
      auto table_info = metadata->GetTableInfo(colocated_table_id.colocation_id());
      DCHECK(!table_info.ok() || (*table_info)->IsVectorIndex())
          << "Table with colocation id " << colocated_table_id.colocation_id()
          << " in non-colocated tablet " << context.tablet_peer.tablet_id()
          << " is not a vector index, but the xCluster target would skip its schema changes";
    }
  }

  auto* record = records->Add();
  record->set_operation(CDCRecordPB::CHANGE_METADATA);
  record->set_time(msg.hybrid_time());
  msg.change_metadata_request().ToGoogleProtobuf(record->mutable_change_metadata_request());
  return true;
}

HybridTime GetSafeTimeForTarget(
    const HybridTime leader_safe_time,
    HybridTime ht_of_last_returned_message,
    HaveMoreMessages have_more_messages) {
  if (have_more_messages) {
    return ht_of_last_returned_message;
  }

  if (ht_of_last_returned_message.is_valid()) {
    if (!leader_safe_time.is_valid() || ht_of_last_returned_message > leader_safe_time) {
      return ht_of_last_returned_message;
    }
  }

  return leader_safe_time;
}
Result<XClusterRecordsResult> PopulateXClusterRecords(
    const XClusterRecordsContext& context, const consensus::ReplicateMsgs& messages,
    google::protobuf::RepeatedPtrField<CDCRecordPB>* records) {
  XClusterRecordsResult result;
  for (const auto& msg_ptr : messages) {
    const auto& msg = *msg_ptr;
    switch (msg.op_type()) {
      case consensus::OperationType::UPDATE_TRANSACTION_OP:
        RETURN_NOT_OK(PopulateTransactionRecord(context, msg, records));
        break;
      case consensus::OperationType::WRITE_OP:
        RETURN_NOT_OK(PopulateWriteRecord(context, msg, records));
        break;
      case consensus::OperationType::SPLIT_OP:
        RETURN_NOT_OK(PopulateSplitOpRecord(context, msg, records));
        break;
      case consensus::OperationType::CHANGE_METADATA_OP:
        result.stopped_at_change_metadata =
            VERIFY_RESULT(PopulateChangeMetadataRecord(context, msg, records));
        break;
      default:
        // Nothing to do for other operation types.
        break;
    }
    result.last_op_id = OpId::FromPB(msg.id());
    result.last_hybrid_time = HybridTime(msg.hybrid_time());
    if (result.stopped_at_change_metadata) {
      break;
    }
  }
  return result;
}

}  // namespace

Status GetChangesForXCluster(const XClusterGetChangesContext& context) {
  SCHECK(context.tablet_peer, NotFound, Format("Tablet id $0 not found", context.tablet_id));
  RSTATUS_DCHECK_EQ(
      context.stream_metadata->GetRecordFormat(), CDCRecordFormat::WAL, IllegalState,
      "xCluster only supports WAL record format");

  auto tablet = VERIFY_RESULT(context.tablet_peer->shared_tablet());
  auto consensus = VERIFY_RESULT(context.tablet_peer->GetConsensus());
  auto term = consensus->LeaderTerm();
  SCHECK_GT(
      term, 0, NotFound, Format("Leader term for tablet $0 is not valid", context.tablet_id));

  auto leader_safe_time = VERIFY_RESULT(context.tablet_peer->LeaderSafeTime());
  SCHECK(
      !leader_safe_time.is_special(), IllegalState, "Leader safe time for tablet $0 is not valid",
      context.tablet_id);

  auto stream_tablet_metadata = context.stream_metadata->GetTabletMetadata(context.tablet_id);
  // There should only be one thread at a time calling GetChanges per tablet. But we cannot trust
  // calls we get over the network so we lock here.
  std::lock_guard l(stream_tablet_metadata->mutex_);
  stream_tablet_metadata->ResetOnTermChange(term);

  bool update_apply_safe_time = false;
  auto now = MonoTime::Now();
  auto* txn_participant = tablet->transaction_participant();
  // Check if both the table and stream are transactional.
  bool transactional = (txn_participant != nullptr) && context.stream_metadata->IsTransactional();

  // In order to provide a transactionally consistent WAL, we need to perform the below steps:
  // If last_apply_safe_time is kInvalid
  //  1. last_apply_safe_time = Tablet Safe time
  //  2. Resolve all intents, so the APPLY records of committed transactions are in the WAL
  //  3. Set apply_safe_time_checkpoint_op_id = max raft-replicated opId
  //  4. If we send all records including apply_safe_time_checkpoint_op_id in the
  //     GetChangesResponsePB
  //    a. Set response.safe_time to last_apply_safe_time
  //    b. Reset last_apply_safe_time and apply_safe_time_checkpoint_op_id
  //  5. Else don't set any response.apply_safe_time. The next GetChanges RPC will reuse the
  //     computed last_apply_safe_time and apply_safe_time_checkpoint_op_id
  // ResolveIntents waits for the transaction loader, so while it loads, records are sent without
  // an apply safe time instead of blocking the poll.
  if (transactional && !stream_tablet_metadata->last_apply_safe_time_.is_valid() &&
      txn_participant->AllTransactionsLoaded()) {
    // See if its time to update the apply safe time.
    if (txn_participant->GetNumRunningTransactions() == 0 ||
        !stream_tablet_metadata->last_apply_safe_time_update_time_ ||
        stream_tablet_metadata->last_apply_safe_time_update_time_ +
                (FLAGS_xcluster_consistent_wal_safe_time_frequency_ms * 1ms) <
            now) {
      update_apply_safe_time = true;
      // Resolve intents, so the APPLY records of transactions committed at or before
      // leader_safe_time are in the WAL, making it a valid apply_safe_time candidate.
      RETURN_NOT_OK(txn_participant->ResolveIntents(
          leader_safe_time, context.deadline, tablet::WaitForApply::kFalse));
    }
  }

  auto read_result = VERIFY_RESULT(consensus->ReadReplicatedMessagesForXCluster(
      context.from_op_id, context.deadline, /*fetch_single_entry=*/false));
  auto& read_ops = read_result.result;
  *context.last_readable_opid_index = read_result.majority_replicated_index;

  if (update_apply_safe_time) {
    VLOG(4) << "Updating apply safe time for tablet " << context.tablet_id
            << ", stream: " << context.stream_id << ", last_apply_safe_time: " << leader_safe_time
            << ", apply_safe_time_checkpoint_op_id: " << read_result.majority_replicated_index
            << ", last_apply_safe_time_update_time: " << now.ToString();
    DCHECK(!stream_tablet_metadata->last_apply_safe_time_.is_valid());
    stream_tablet_metadata->last_apply_safe_time_ = leader_safe_time;

    DCHECK_EQ(stream_tablet_metadata->apply_safe_time_checkpoint_op_id_, 0);
    stream_tablet_metadata->apply_safe_time_checkpoint_op_id_ =
        read_result.majority_replicated_index;

    stream_tablet_metadata->last_apply_safe_time_update_time_ = now;
  }

  ScopedTrackedConsumption consumption;
  if (read_ops.read_from_disk_size && context.mem_tracker) {
    consumption = ScopedTrackedConsumption(context.mem_tracker, read_ops.read_from_disk_size);
  }

  ReplicateMsgs& messages = read_ops.messages;
  // Get the last checkpoint of records read, even if it is external.
  OpId last_checkpoint =
      messages.empty() ? context.from_op_id : OpId::FromPB(messages.back()->id());
  // Loop-prevention filter. Streams stamped with xcluster_use_target_applied_filter drop only WAL
  // entries that were applied by an xCluster consumer; legacy streams use the historical
  // external_hybrid_time filter.
  const bool use_target_applied_filter = context.stream_metadata->UseTargetAppliedFilter();
  EraseIf(
      [use_target_applied_filter](const auto& msg) {
        const auto& write = msg->write();
        if (use_target_applied_filter) {
          return write.xcluster_target_applied();
        }
        return write.has_external_hybrid_time();
      },
      &messages);

  *context.have_more_messages =
      PREDICT_FALSE(FLAGS_TEST_xcluster_simulate_have_more_records) ? HaveMoreMessages::kTrue
                                                                    : read_ops.have_more_messages;
  XClusterRecordsContext records_context = {
      .tablet_peer = *context.tablet_peer,
      .db_oid_to_get_sequences_for = context.stream_metadata->GetDbOidToGetSequencesFor(),
      .include_subtransactions = context.override_include_subtransactions.value_or(
          FLAGS_xcluster_enable_subtxn_abort_propagation),
      .update_on_split_op_func =
          [&context](const consensus::ReplicateMsg& msg) {
            auto s = context.update_on_split_op_func(msg);
            if (!s.ok()) {
              LOG(INFO) << "Not replicating SPLIT_OP yet for tablet: " << context.tablet_id
                        << ", stream: " << context.stream_id << " : " << s;
            }
            return s;
          },
  };
  auto records_result = VERIFY_RESULT(
      PopulateXClusterRecords(records_context, messages, context.resp->mutable_records()));
  auto ht_of_last_returned_message = records_result.last_hybrid_time;

  OpId checkpoint;
  if (records_result.stopped_at_change_metadata) {
    *context.have_more_messages = HaveMoreMessages::kTrue;
    checkpoint = records_result.last_op_id;
  } else {
    // Processed the entire batch of messages we read, so set checkpoint to last opid of those
    // records. This also ensures we don't try to reread external records again on future calls.
    checkpoint = last_checkpoint;
  }

  if (consumption) {
    consumption.Add(context.resp->SpaceUsedLong());
  }

  if (transactional) {
    // We can set the apply_safe_time if no messages were read from the WAL and there is nothing
    // to send. Or, the apply_safe_time_checkpoint_op_id_ was included in the response.
    if (stream_tablet_metadata->last_apply_safe_time_.is_valid()) {
      if ((checkpoint.index == 0 && !read_ops.have_more_messages) ||
          checkpoint.index >= stream_tablet_metadata->apply_safe_time_checkpoint_op_id_) {
        if (FLAGS_TEST_xcluster_producer_modify_sent_apply_safe_time_ms != 0) {
          stream_tablet_metadata->last_apply_safe_time_ =
              stream_tablet_metadata->last_apply_safe_time_.AddMilliseconds(
                  FLAGS_TEST_xcluster_producer_modify_sent_apply_safe_time_ms);
        }
        context.resp->set_safe_hybrid_time(
            stream_tablet_metadata->last_apply_safe_time_.ToUint64());
        // Clear out the checkpoint and recompute it on next call.
        stream_tablet_metadata->apply_safe_time_checkpoint_op_id_ = 0;
        stream_tablet_metadata->last_apply_safe_time_ = HybridTime::kInvalid;
      }
    }
  } else {
    // Non-transactional path: used for non-transactional tables (currently sequences_data), as well
    // as non-transactional YCQL and non-transactional semi-automatic YSQL xCluster streams.
    auto safe_time = GetSafeTimeForTarget(
        leader_safe_time, ht_of_last_returned_message, *context.have_more_messages);
    // safe_time is invalid when have_more_messages is true but every message in this batch was an
    // external write that EraseIf filtered out (e.g., during the transient bidirectional window of
    // an xCluster DR switchover).  Leave safe_hybrid_time unset rather than sending an invalid
    // value: the consumer guards on has_safe_hybrid_time() and would discard it anyway (logging a
    // spurious WARNING), and the checkpoint has already advanced past the external writes so the
    // next poll returns a valid safe time.
    if (safe_time.is_valid()) {
      context.resp->set_safe_hybrid_time(safe_time.ToUint64());
    }
  }

  *context.msgs_holder = consensus::ReplicateMsgsHolder(
      /*ops=*/nullptr, std::move(messages), std::move(consumption));
  (checkpoint.index > 0 ? checkpoint : context.from_op_id).ToPB(
      context.resp->mutable_checkpoint()->mutable_op_id());

  // Make sure we are still the leader, and the entire function run while under the same term.
  SCHECK_EQ(
      term, consensus->LeaderTerm(), NotFound,
      Format("Leader term for tablet has changed", context.tablet_id));

  VLOG(3) << "Sending GetChanges response for tablet " << context.tablet_id
          << ", stream: " << context.stream_id
          << ", checkpoint: " << context.resp->checkpoint().ShortDebugString()
          << ", safe_hybrid_time: " << context.resp->safe_hybrid_time()
          << ", wal_segment_index: " << context.resp->wal_segment_index()
          << ", num_records: " << context.resp->records_size();

  return Status::OK();
}

} // namespace yb::cdc
