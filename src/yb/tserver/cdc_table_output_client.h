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

#include <atomic>
#include <memory>
#include <mutex>
#include <optional>
#include <unordered_map>
#include <unordered_set>

#include "yb/client/client_fwd.h"

#include "yb/common/entity_ids_types.h"

#include "yb/tserver/xcluster_output_client.h"

namespace yb::tserver {

// Writes the changes that a CdcTablePoller received from the CDCSDK GetChanges of one tablet into
// the CDC table (pg_yb_cdc_changes) of the tablet's database, one row per changed row.
//
// The writes are upserts that are not part of a transaction. The primary key of a row is derived
// from the change alone, so applying a batch again, in full or in part, leaves the table as if it
// had been applied once. The poller relies on that to retry a failed batch and to re-read changes
// after a leader change.
//
// The before and after columns hold the row images undecoded, a serialized CdcTableImagePB each,
// for the reader of the table to convert to datums the way a walsender does with a GetChanges
// response. An image has the attribute number, the type OID and the QLValuePB of every column of
// the change, and no value for NULL. The column is NULL when the change has no such image.
class CdcTableOutputClient : public XClusterOutputClientIf,
                             public std::enable_shared_from_this<CdcTableOutputClient> {
 public:
  // Changes of tables other than published_table_ids are dropped. nullopt keeps all of them.
  CdcTableOutputClient(
      XClusterPoller* poller, const TableId& cdc_table_id, client::YBClient& local_client,
      rocksdb::RateLimiter* rate_limiter,
      std::optional<std::unordered_set<TableId>> published_table_ids);

  void StartShutdown() override;
  void CompleteShutdown() override EXCLUDES(mutex_);

  void ApplyChanges(std::shared_ptr<cdc::GetChangesResponsePB> resp) override;

  // Whether ApplyChanges has to see the response: it has a change of a published table to write,
  // or the BEGIN of a transaction with subtransactions rolled back to a savepoint, which the
  // transaction's changes in later responses are written with.
  static bool NeedsApply(
      const cdc::GetChangesResponsePB& resp,
      const std::optional<std::unordered_set<TableId>>& published_table_ids);
  bool NeedsApply(const cdc::GetChangesResponsePB& resp) const {
    return NeedsApply(resp, published_table_ids_);
  }

  // Maps the schema versions of an xCluster source to those of its target, which do not exist here.
  void UpdateSchemaVersionMappings(
      const cdc::XClusterSchemaVersionMap& schema_version_map,
      const cdc::ColocatedSchemaVersionMap& colocated_schema_version_map) override {}

 private:
  struct Batch;

  Status OpenTable();

  // The PostgreSQL OID of the table of a change, which a rewrite keeps while it gives the table a
  // new DocDB table and relfilenode. The reader opens the relation by it, whether or not the table
  // still exists when the change is read.
  Result<uint32_t> TableOid(const TableId& table_id, uint32_t relfilenode);

  // Adds one upsert to the batch for every row change in its GetChanges response.
  Status AddWrites(Batch& batch);

  void FlushDone(const std::shared_ptr<Batch>& batch, client::FlushStatus* flush_status);

  void Respond(const Status& status, const Batch& batch) EXCLUDES(mutex_);

  TabletId PolledTabletId() EXCLUDES(mutex_);

  const TableId cdc_table_id_;
  client::YBClient& local_client_;
  rocksdb::RateLimiter* const rate_limiter_;
  const std::optional<std::unordered_set<TableId>> published_table_ids_;

  // Only accessed by ApplyChanges, which the poller never runs concurrently.
  client::YBTablePtr table_;
  int32_t origin_id_column_id_ = 0;
  int32_t op_column_id_ = 0;
  int32_t table_oid_column_id_ = 0;
  int32_t before_column_id_ = 0;
  int32_t after_column_id_ = 0;
  int32_t aborted_subtxns_column_id_ = 0;

  // The transaction whose BEGIN came last, and its subtransactions rolled back to a savepoint as
  // the little endian uint32s of a SubtxnSetPB. A transaction can span GetChanges responses.
  std::string current_transaction_id_;
  std::string current_aborted_subtxns_;

  // DocDB table id -> TableOid. A table id is never reused for another table.
  std::unordered_map<TableId, uint32_t> table_oids_;

  bool test_failed_commit_ = false;

  std::atomic<bool> shutdown_{false};
  // Held while calling the poller. CompleteShutdown takes it to wait for such a call to finish.
  std::mutex mutex_;
  // Unsafe to use after shutdown.
  XClusterPoller* const poller_ GUARDED_BY(mutex_);
};

}  // namespace yb::tserver
