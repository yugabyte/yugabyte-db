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

#include "yb/tserver/cdc_table_output_client.h"

#include "yb/cdc/cdc_consumer.pb.h"
#include "yb/cdc/cdc_service.pb.h"
#include "yb/cdc/cdc_table_columns.h"

#include "yb/client/client.h"
#include "yb/client/error.h"
#include "yb/client/schema.h"
#include "yb/client/session.h"
#include "yb/client/table.h"
#include "yb/client/table_info.h"
#include "yb/client/yb_op.h"

#include "yb/common/entity_ids.h"
#include "yb/common/pgsql_protocol.messages.h"
#include "yb/common/ql_value.h"
#include "yb/common/wire_protocol.h"

#include "yb/gutil/casts.h"

#include "yb/rocksdb/rate_limiter.h"

#include "yb/rpc/sidecars.h"

#include "yb/tserver/xcluster_poller.h"

#include "yb/util/flags.h"
#include "yb/util/logging.h"
#include "yb/util/result.h"
#include "yb/util/status_format.h"
#include "yb/util/uuid.h"
#include "yb/util/yb_partition.h"

DECLARE_int32(cdc_write_rpc_timeout_ms);

DEFINE_test_flag(bool, cdc_table_output_client_fail_writes, false,
    "Fails every write of polled changes to a CDC table.");

DEFINE_test_flag(string, cdc_table_output_client_fail_commit_once_tablet, "",
    "Fails, once per CDC table poller of this tablet and after adding its writes, the first write "
    "of polled changes that has both rows and the COMMIT of a transaction whose BEGIN came in an "
    "earlier write.");

namespace yb::tserver {

namespace {

// The CDC table spreads the changes over this many values of its hash column.
constexpr uint32_t kNumBuckets = 256;

// The columns of the tuple as a serialized image, in the form described in the header. nullopt if
// the tuple has no columns, which is how the CDC service sends an image it does not have.
Result<std::optional<std::string>> TupleToImage(
    const google::protobuf::RepeatedPtrField<DatumMessagePB>& tuple) {
  cdc::CdcTableImagePB image;
  for (const auto& datum : tuple) {
    // An entry without a name only keeps the old and the new tuple the same length.
    if (!datum.has_column_name()) {
      continue;
    }
    // A request that is not from a walsender gets decoded values, without attribute numbers.
    SCHECK(
        datum.has_col_attr_num() && datum.has_column_type() &&
            (datum.has_pg_ql_value() || datum.has_pg_catalog_value()),
        IllegalState, "Column $0 lacks its attribute number, type or undecoded value",
        datum.column_name());

    auto* column = image.add_columns();
    column->set_attnum(datum.col_attr_num());
    column->set_type_oid(narrow_cast<uint32_t>(datum.column_type()));
    const auto& ql_value =
        datum.has_pg_catalog_value() ? datum.pg_catalog_value() : datum.pg_ql_value();
    if (!IsNull(ql_value)) {
      *column->mutable_value() = ql_value;
    }
  }
  if (image.columns().empty()) {
    return std::nullopt;
  }
  return image.SerializeAsString();
}

// The 16 bytes that YSQL stores for a uuid, from its hex form with or without dashes. The nil
// UUID for an empty string.
Result<std::string> UuidBytesFromHex(const std::string& hex) {
  std::string bytes;
  VERIFY_RESULT(Uuid::FromHexStringBigEndian(hex)).ToBytes(&bytes);
  return bytes;
}

// The op column of the CDC table for a row change, or null for a record that is not one.
const char* RowChangeOp(cdc::RowMessage::Op op) {
  switch (op) {
    case cdc::RowMessage::INSERT: return "I";
    case cdc::RowMessage::UPDATE: return "U";
    case cdc::RowMessage::DELETE: return "D";
    default: return nullptr;
  }
}

bool IsPublished(
    const cdc::RowMessage& row,
    const std::optional<std::unordered_set<TableId>>& published_table_ids) {
  return !published_table_ids || published_table_ids->contains(row.table_id());
}

// Same value as yb_hash_code(row_ybctid) % kNumBuckets in YSQL.
int32_t BucketId(const std::string& ybctid) {
  QLValuePB value;
  value.set_binary_value(ybctid);
  std::string encoded;
  AppendToKey(value, &encoded);
  return YBPartition::HashColumnCompoundValue(encoded) % kNumBuckets;
}

}  // namespace

struct CdcTableOutputClient::Batch {
  std::shared_ptr<cdc::GetChangesResponsePB> get_changes_response;
  client::YBSessionPtr session;
  rpc::Sidecars sidecars;
  std::vector<client::YBPgsqlWriteOpPtr> ops;
  // The transaction state before AddWrites, restored when the batch fails: the poller applies the
  // same response again, which can start inside a transaction whose BEGIN came in an earlier one.
  std::string transaction_id_before;
  std::string aborted_subtxns_before;
  // Whether the batch has the COMMIT of a transaction whose BEGIN came in an earlier batch.
  bool commits_earlier_transaction = false;
  // The serialized size of ops.
  uint64_t bytes = 0;
};

CdcTableOutputClient::CdcTableOutputClient(
    XClusterPoller* poller, const TableId& cdc_table_id, client::YBClient& local_client,
    rocksdb::RateLimiter* rate_limiter,
    std::optional<std::unordered_set<TableId>> published_table_ids)
    : cdc_table_id_(cdc_table_id),
      local_client_(local_client),
      rate_limiter_(rate_limiter),
      published_table_ids_(std::move(published_table_ids)),
      poller_(poller) {}

void CdcTableOutputClient::StartShutdown() { shutdown_ = true; }

void CdcTableOutputClient::CompleteShutdown() {
  // Wait for a call into the poller that started before the shutdown.
  std::lock_guard l(mutex_);
}

Status CdcTableOutputClient::OpenTable() {
  auto table = VERIFY_RESULT(local_client_.OpenTable(cdc_table_id_));
  const auto& schema = table->schema();

  SCHECK_EQ(
      schema.num_key_columns(), cdc::kCdcTableNumKeyColumns, IllegalState,
      "Unexpected primary key of the CDC table");
  for (size_t i = 0; i < cdc::kCdcTableNumKeyColumns; ++i) {
    // Column() returns a temporary.
    const std::string column_name = schema.Column(i).name();
    SCHECK_EQ(
        column_name, cdc::kCdcTableColumns[i].name, IllegalState,
        "Unexpected primary key of the CDC table");
  }

  auto column_id = [&schema](const char* name) -> Result<int32_t> {
    auto idx = schema.FindColumn(name);
    SCHECK_GE(idx, 0, NotFound, Format("Column $0 not found in the CDC table", name));
    return schema.ColumnId(idx);
  };
  origin_id_column_id_ = VERIFY_RESULT(column_id("origin_id"));
  op_column_id_ = VERIFY_RESULT(column_id("op"));
  table_oid_column_id_ = VERIFY_RESULT(column_id("table_oid"));
  before_column_id_ = VERIFY_RESULT(column_id("before"));
  after_column_id_ = VERIFY_RESULT(column_id("after"));
  aborted_subtxns_column_id_ = VERIFY_RESULT(column_id("aborted_subtxns"));

  table_ = std::move(table);
  return Status::OK();
}

Result<uint32_t> CdcTableOutputClient::TableOid(const TableId& table_id, uint32_t relfilenode) {
  // A catalog table keeps its OID as its relfilenode.
  if (relfilenode < kPgFirstNormalObjectId) {
    return relfilenode;
  }
  if (auto it = table_oids_.find(table_id); it != table_oids_.end()) {
    return it->second;
  }
  // A table is polled until the CDC safe time passes the time it left the slots' scope, and the
  // master keeps it hidden until then, so a dropped table is still found.
  const auto info = VERIFY_RESULT(
      local_client_.GetYBTableInfoById(table_id, /* include_hidden= */ true));
  const auto oid =
      info.pg_table_id.empty() ? relfilenode : VERIFY_RESULT(GetPgsqlTableOid(info.pg_table_id));
  table_oids_.emplace(table_id, oid);
  return oid;
}

Status CdcTableOutputClient::AddWrites(Batch& batch) {
  if (!table_) {
    RETURN_NOT_OK(OpenTable());
  }
  auto arena = SharedThreadSafeArena();
  bool began_transaction = false;
  for (const auto& record : batch.get_changes_response->cdc_sdk_proto_records()) {
    const auto& row = record.row_message();
    const char* op = RowChangeOp(row.op());
    switch (row.op()) {
      case cdc::RowMessage::BEGIN:
        began_transaction = true;
        // The CDC service sets the aborted subtransactions only on the BEGIN of a transaction, and
        // only with transactional DDL, for the walsender's reads of the transaction's intents.
        current_transaction_id_ = row.transaction_id();
        current_aborted_subtxns_.clear();
        for (const auto value : row.aborted_subtxns().set()) {
          for (int shift = 0; shift < 32; shift += 8) {
            current_aborted_subtxns_.push_back(static_cast<char>((value >> shift) & 0xff));
          }
        }
        continue;
      case cdc::RowMessage::COMMIT:
        if (!current_transaction_id_.empty() && !began_transaction) {
          batch.commits_earlier_transaction = true;
        }
        current_transaction_id_.clear();
        current_aborted_subtxns_.clear();
        continue;
      // TODO: DDL records. BEGIN and COMMIT are otherwise implied by the commit time and
      // transaction id of the rows, and SAFEPOINT only carries the safe time.
      default: break;
    }
    // A colocated tablet also returns the changes of the unpublished tables of the stream.
    // TODO(#38838): published_table_ids_ is the list from when the poller started, so the rows of
    // a table that is created in, or added to the publication of, an already polled colocated
    // tablet are dropped until the poller is recreated. Following the registry on each request
    // still leaves a race: the master publishes the new table list about 0.5 s before the tservers
    // have it, polls of the tablet in that window use the old list, and the new table's rows are
    // dropped.
    if (!op || !IsPublished(row, published_table_ids_)) {
      continue;
    }
    SCHECK(
        row.has_commit_time() && row.has_record_time() && row.has_table_id() &&
            row.has_primary_key(),
        IllegalState, "Change cannot be identified uniquely: $0", record.ShortDebugString());

    if (!batch.session) {
      batch.session = local_client_.NewSession(
          MonoDelta::FromMilliseconds(FLAGS_cdc_write_rpc_timeout_ms));
      // FlushDone must not run inside FlushAsync, which is called with the poller's mutex held.
      batch.session->set_allow_local_calls_in_curr_thread(false);
    }

    auto write = client::YBPgsqlWriteOp::NewInsert(table_, arena, &batch.sidecars);
    auto* req = write->mutable_request();
    // An upsert neither reads the row nor fails if it exists, which is what makes applying a
    // change twice harmless.
    req->set_stmt_type(PgsqlWriteRequestPB::PGSQL_UPSERT);

    // The key columns, in the order of cdc::kCdcTableColumns.
    auto add_range = [req] { return req->add_range_column_values()->mutable_value(); };
    req->add_partition_column_values()->mutable_value()->set_int32_value(
        BucketId(row.primary_key()));
    add_range()->set_int64_value(row.commit_time());
    // A single shard transaction has no transaction id, and gets the nil UUID.
    add_range()->dup_binary_value(VERIFY_RESULT(UuidBytesFromHex(row.transaction_id())));
    add_range()->set_int64_value(row.record_time());
    add_range()->set_int64_value(record.cdc_sdk_op_id().write_id());
    const auto relfilenode = VERIFY_RESULT(GetPgsqlTableOid(row.table_id()));
    add_range()->set_uint32_value(relfilenode);
    add_range()->dup_binary_value(row.primary_key());

    auto add_column = [req](int32_t column_id) {
      auto* column = req->add_column_values();
      column->set_column_id(column_id);
      return column->mutable_expr()->mutable_value();
    };
    if (row.has_xrepl_origin_id()) {
      add_column(origin_id_column_id_)->set_int32_value(row.xrepl_origin_id());
    }
    add_column(op_column_id_)->dup_string_value(op);
    add_column(table_oid_column_id_)->set_uint32_value(
        VERIFY_RESULT(TableOid(row.table_id(), relfilenode)));
    if (auto before = VERIFY_RESULT(TupleToImage(row.old_tuple()))) {
      add_column(before_column_id_)->dup_binary_value(*before);
    }
    if (auto after = VERIFY_RESULT(TupleToImage(row.new_tuple()))) {
      add_column(after_column_id_)->dup_binary_value(*after);
    }
    if (!current_aborted_subtxns_.empty() && row.transaction_id() == current_transaction_id_) {
      add_column(aborted_subtxns_column_id_)->dup_binary_value(current_aborted_subtxns_);
    }

    batch.bytes += req->SerializedSize();
    batch.session->Apply(write);
    batch.ops.push_back(std::move(write));
  }
  return Status::OK();
}

bool CdcTableOutputClient::NeedsApply(
    const cdc::GetChangesResponsePB& resp,
    const std::optional<std::unordered_set<TableId>>& published_table_ids) {
  for (const auto& record : resp.cdc_sdk_proto_records()) {
    const auto& row = record.row_message();
    if (RowChangeOp(row.op()) ? IsPublished(row, published_table_ids)
                              : (row.op() == cdc::RowMessage::BEGIN && row.has_aborted_subtxns())) {
      return true;
    }
  }
  return false;
}

void CdcTableOutputClient::ApplyChanges(std::shared_ptr<cdc::GetChangesResponsePB> resp) {
  auto batch = std::make_shared<Batch>();
  batch->get_changes_response = std::move(resp);

  if (PREDICT_FALSE(FLAGS_TEST_cdc_table_output_client_fail_writes)) {
    Respond(STATUS(IllegalState, "Failed by TEST_cdc_table_output_client_fail_writes"), *batch);
    return;
  }

  batch->transaction_id_before = current_transaction_id_;
  batch->aborted_subtxns_before = current_aborted_subtxns_;
  auto status = AddWrites(*batch);
  if (status.ok() &&
      PREDICT_FALSE(!FLAGS_TEST_cdc_table_output_client_fail_commit_once_tablet.empty()) &&
      batch->commits_earlier_transaction && !batch->ops.empty() && !test_failed_commit_ &&
      PolledTabletId() == FLAGS_TEST_cdc_table_output_client_fail_commit_once_tablet) {
    test_failed_commit_ = true;
    status = STATUS(IllegalState, "Failed by TEST_cdc_table_output_client_fail_commit_once_tablet");
  }
  if (!status.ok() || batch->ops.empty()) {
    if (batch->session) {
      batch->session->Abort();
    }
    Respond(status, *batch);
    return;
  }

  rate_limiter_->Request(batch->get_changes_response->ByteSizeLong(), IOPriority::kHigh);
  batch->session->FlushAsync(
      [weak_this = weak_from_this(), batch](client::FlushStatus* flush_status) {
        if (auto shared_this = weak_this.lock()) {
          shared_this->FlushDone(batch, flush_status);
        }
      });
}

void CdcTableOutputClient::FlushDone(
    const std::shared_ptr<Batch>& batch, client::FlushStatus* flush_status) {
  auto status = flush_status->status;
  if (!status.ok() && !flush_status->errors.empty()) {
    status = flush_status->errors.front()->status();
  }
  for (const auto& op : batch->ops) {
    if (!status.ok()) {
      break;
    }
    const auto& response = op->response();
    if (response.status() != PgsqlResponsePB::PGSQL_STATUS_OK) {
      status = response.error_status().empty()
          ? STATUS_FORMAT(
                InternalError, "Write to the CDC table failed: $0",
                PgsqlResponsePB::RequestStatus_Name(response.status()))
          : StatusFromPB(*response.error_status().rbegin());
    }
  }
  Respond(status, *batch);
}

TabletId CdcTableOutputClient::PolledTabletId() {
  std::lock_guard l(mutex_);
  return shutdown_ ? TabletId() : poller_->GetProducerTabletInfo().tablet_id;
}

void CdcTableOutputClient::Respond(const Status& status, const Batch& batch) {
  if (!status.ok()) {
    current_transaction_id_ = batch.transaction_id_before;
    current_aborted_subtxns_ = batch.aborted_subtxns_before;
  }
  std::lock_guard l(mutex_);
  if (shutdown_) {
    return;
  }
  XClusterOutputClientResponse response;
  response.status = status;
  response.get_changes_response = batch.get_changes_response;
  response.processed_record_count = status.ok() ? static_cast<uint32_t>(batch.ops.size()) : 0;
  // A batch that failed may have written some of its rows. The poller applies it again, and the
  // rows are counted then, once.
  response.written_bytes = status.ok() ? batch.bytes : 0;
  poller_->ApplyChangesCallback(std::move(response));
}

}  // namespace yb::tserver
