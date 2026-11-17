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

#pragma once

#include <memory>
#include <optional>

#include <boost/functional/hash.hpp>
#include <boost/unordered_map.hpp>

#include "yb/cdc/cdc_service.pb.h"
#include "yb/cdc/cdc_types.h"
#include "yb/client/client_fwd.h"
#include "yb/common/common_fwd.h"
#include "yb/common/opid.h"
#include "yb/common/transaction.h"
#include "yb/consensus/consensus_fwd.h"
#include "yb/dockv/dockv_fwd.h"
#include "yb/tablet/tablet_fwd.h"
#include "yb/util/monotime.h"
#include "yb/master/master_replication.pb.h"
#include "yb/gutil/thread_annotations.h"

namespace yb {

class MemTracker;

namespace cdc {

struct SchemaDetails {
  SchemaVersion schema_version;
  std::shared_ptr<Schema> schema;
  // Set when the schema was loaded while decoding a transaction's intents, so it can be a schema
  // from inside that transaction. Checked against the schema at commit once the transaction is
  // streamed.
  bool loaded_in_txn = false;
};
// We will maintain a map for each stream, tablet pait. The schema details will correspond to the
// the current 'running' schema.
using SchemaDetailsMap = std::map<TableId, SchemaDetails>;
using TableSchemaPackingStorage = std::unordered_map<TableId, dockv::SchemaPackingStorage>;
using consensus::HaveMoreMessages;

struct CDCThroughputMetrics {
  uint64_t records_sent = 0;
  uint64_t bytes_sent = 0;
};

using UpdateOnSplitOpFunc = std::function<Status(const consensus::ReplicateMsg&)>;

class StreamMetadata;

struct XClusterGetChangesContext {
  const xrepl::StreamId& stream_id;
  const TabletId&  tablet_id;
  const OpId& from_op_id;
  const std::shared_ptr<tablet::TabletPeer>& tablet_peer;
  UpdateOnSplitOpFunc update_on_split_op_func;
  const std::shared_ptr<MemTracker>& mem_tracker;
  const CoarseTimePoint& deadline;
  StreamMetadata* stream_metadata;
  consensus::ReplicateMsgsHolder* msgs_holder;
  GetChangesResponsePB* resp;
  HaveMoreMessages* have_more_messages;
  int64_t* last_readable_opid_index;
};

struct XClusterRecordsContext {
  const tablet::TabletPeer& tablet_peer;
  // When set, only sequences_data rows of this database are converted.
  std::optional<uint32_t> db_oid_to_get_sequences_for;
  // Row records carry their subtransaction id and apply records the aborted subtransactions, so
  // the target can drop rows of rolled-back savepoints.
  bool include_subtransactions = false;
  // Called for a split of this tablet before its record is added; an error fails the conversion.
  // When unset, split operations produce no record.
  UpdateOnSplitOpFunc update_on_split_op_func;
};

struct XClusterRecordsResult {
  // Id and hybrid time of the last message converted.
  OpId last_op_id;
  HybridTime last_hybrid_time;
  // A change metadata record ends a batch: conversion stops right after it.
  bool stopped_at_change_metadata = false;
};

// Converts a tablet's replicated WAL messages into xCluster change records, appended to records.
Result<XClusterRecordsResult> PopulateXClusterRecords(
    const XClusterRecordsContext& context, const consensus::ReplicateMsgs& messages,
    google::protobuf::RepeatedPtrField<CDCRecordPB>* records);

Status GetChangesForCDCSDK(
    const xrepl::StreamId& stream_id,
    const TabletId& tablet_id,
    const CDCSDKCheckpointPB& from_op_id,
    const StreamMetadata& stream_metadata,
    const tablet::TabletPeerPtr& tablet_peer,
    const std::shared_ptr<MemTracker>& mem_tracker,
    const EnumOidLabelMap& enum_oid_label_map,
    const CompositeAttsMap& composite_atts_map,
    CDCSDKRequestSource request_source,
    client::YBClient* client,
    consensus::ReplicateMsgsHolder* msgs_holder,
    GetChangesResponsePB* resp,
    HybridTime* commit_timestamp,
    SchemaDetailsMap* cached_schema_details,
    TableSchemaPackingStorage* schema_packing_storages,
    OpId* last_streamed_op_id,
    int64_t safe_hybrid_time_req,
    std::optional<uint64_t> consistent_snapshot_time,
    int wal_segment_index_req,
    int64_t max_index_in_sort_window_req,
    int64_t* last_readable_opid_index = nullptr,
    const TableId& colocated_table_id = "",
    CoarseTimePoint deadline = CoarseTimePoint::max(),
    std::optional<uint64> getchanges_resp_max_size_bytes = std::nullopt,
    CDCThroughputMetrics* throughput_metrics = nullptr);

Status GetChangesForXCluster(const XClusterGetChangesContext& context);
}  // namespace cdc
}  // namespace yb
