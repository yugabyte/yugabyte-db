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

#include <atomic>
#include <future>
#include <memory>
#include <optional>
#include <shared_mutex>
#include <string>
#include <unordered_set>
#include <vector>

#include "yb/client/table_handle.h"

#include "yb/common/opid.h"

#include "yb/gutil/thread_annotations.h"

#include "yb/util/condition_variable.h"
#include "yb/util/mutex.h"
#include "yb/util/status_fwd.h"
#include "yb/util/tostring.h"

namespace yb {

namespace client {
class YBClient;
}  // namespace client

namespace master {
class IsCreateTableDoneResponsePB;
class CreateTableRequestPB;
}  // namespace master

namespace cdc {
static const char* const kCdcStateTableName = "cdc_state";
static const char* const kCDCSDKVWALInstanceId = "vwal_instance_id";

YB_STRONGLY_TYPED_BOOL(SetActiveTimeToCurrent);

struct CDCStateTableKey {
  TabletId tablet_id;     // HashPrimaryKey
  xrepl::StreamId stream_id;  // PrimaryKey
  TableId colocated_table_id;  // PrimaryKey is StreamId_ColocatedTableId for colocated tables

  CDCStateTableKey(const TabletId& tablet_id, const xrepl::StreamId& stream_id)
      : tablet_id(tablet_id), stream_id(stream_id) {}

  CDCStateTableKey(
      const TabletId& tablet_id,
      const xrepl::StreamId& stream_id,
      const TableId& colocated_table_id)
      : tablet_id(tablet_id), stream_id(stream_id), colocated_table_id(colocated_table_id) {}

  std::string ToString() const;
  std::string CompositeStreamId() const;
  static Result<CDCStateTableKey> FromString(
      const TabletId& tablet_id, const std::string& composite_stream_id);
};

// CDCStateTableEntry represents the cdc_state table row. We can use this object to read and write
// data to the table. Non-key columns are stored as optional fields. During reads these will be
// populated only when they are part of the project. Null are represented as nullopt. During
// write\update any populated field (not nullopt) is written to the table.
struct CDCStateTableEntry {
  explicit CDCStateTableEntry(const TabletId& tablet_id, const xrepl::StreamId& stream_id)
      : key(tablet_id, stream_id) {}
  explicit CDCStateTableEntry(
      const TabletId& tablet_id,
      const xrepl::StreamId& stream_id,
      const TableId& colocated_table_id)
      : key(tablet_id, stream_id, colocated_table_id) {}

  explicit CDCStateTableEntry(const CDCStateTableKey& other) : key(other) {}
  explicit CDCStateTableEntry(CDCStateTableKey&& other) : key(std::move(other)) {}

  CDCStateTableKey key;
  std::optional<OpId> checkpoint;
  std::optional<uint64_t> last_replication_time;

  // CDC Data entries.
  std::optional<uint64_t> active_time;
  std::optional<uint64_t> cdc_sdk_safe_time;
  std::optional<std::string> snapshot_key;
  std::optional<uint64_t> confirmed_flush_lsn;
  std::optional<uint64_t> restart_lsn;
  std::optional<uint32_t> xmin;
  std::optional<uint64_t> record_id_commit_time;
  std::optional<uint64_t> last_pub_refresh_time;
  std::optional<std::string> pub_refresh_times;
  std::optional<std::string> last_decided_pub_refresh_time;
  std::optional<uint32_t> start_hash_range;
  std::optional<uint32_t> end_hash_range;
  std::optional<uint64_t> active_pid;
  // Instance id of the VirtualWAL that set active_pid.
  std::optional<std::string> vwal_instance_id;

  // In the entry of a slot that streams from the CDC table, from the last report of its
  // walsender. The tserver named here publishes the slot's metrics, also while the slot has no
  // walsender, until a walsender on another tserver reports.
  std::optional<std::string> slot_host_tserver;
  // Commit time up to which the walsender has sent the changes to its client.
  std::optional<uint64_t> slot_last_sent_time;
  // Totals over the life of the slot, so that they don't restart with each walsender.
  std::optional<uint64_t> slot_change_event_count;
  std::optional<uint64_t> slot_traffic_sent;
  // The slot's row of pg_stat_replication_slots as its walsender last had it, in a format that
  // only postgres reads. Kept here so that the statistics are those of the slot, on whichever
  // node its walsender runs or is asked about.
  std::optional<std::string> slot_pg_stats;

  std::string ToString() const;
};

struct CDCStateTableEntrySelector {
  CDCStateTableEntrySelector() = default;
  CDCStateTableEntrySelector&& IncludeCheckpoint();
  CDCStateTableEntrySelector&& IncludeLastReplicationTime();
  CDCStateTableEntrySelector&& IncludeData();
  CDCStateTableEntrySelector&& IncludeAll();
  CDCStateTableEntrySelector&& IncludeActiveTime();
  CDCStateTableEntrySelector&& IncludeCDCSDKSafeTime();
  CDCStateTableEntrySelector&& IncludeSnapshotKey();
  CDCStateTableEntrySelector&& IncludeConfirmedFlushLSN();
  CDCStateTableEntrySelector&& IncludeRestartLSN();
  CDCStateTableEntrySelector&& IncludeXmin();
  CDCStateTableEntrySelector&& IncludeRecordIdCommitTime();
  CDCStateTableEntrySelector&& IncludeLastPubRefreshTime();
  CDCStateTableEntrySelector&& IncludePubRefreshTimes();
  CDCStateTableEntrySelector&& IncludeLastDecidedPubRefreshTime();
  CDCStateTableEntrySelector&& IncludeStartHashRange();
  CDCStateTableEntrySelector&& IncludeEndHashRange();
  CDCStateTableEntrySelector&& IncludeActivePid();
  std::unordered_set<std::string> columns_;
};

class CDCStateTableRange;

class ShutDownState {
 public:
  bool SetShuttingDown();
  // This method does not mutate state. Takes a non-const ref to prevent callers from passing
  // a temporary.
  Status WaitForShutdownOr(bool& state) const;
  void UpdateAndBroadcast(bool& var) const;

 private:
  mutable Mutex mutex_;
  mutable ConditionVariable cv_{&mutex_};
  bool shutting_down_ GUARDED_BY(mutex_) = false;
};

// CDCStateTable is a wrapper class to access the cdc_state table. This handle the YQL table schema
// creation, data serialization\deserialization and column name to id conversions. It internally
// uses the YBClient and YBSession to access the table.
class CDCStateTable {
 public:
  // Write condition on an entry of the data map column: data[key] = value.
  struct DataEntryCondition {
    std::string key;
    std::string value;

    std::string ToString() const { return YB_STRUCT_TO_STRING(key, value); }
  };

  explicit CDCStateTable(std::shared_future<client::YBClient*> client_future);

  static const std::string& GetNamespaceName();
  static const std::string& GetTableName();
  static Result<master::CreateTableRequestPB> GenerateCreateCdcStateTableRequest();

  Status InsertEntries(const std::vector<CDCStateTableEntry>& entries) EXCLUDES(mutex_);
  Status InsertEntriesAsync(
      const std::vector<CDCStateTableEntry>& entries, StdStatusCallback callback) EXCLUDES(mutex_);
  // Waits for the write until the deadline, after which the write may still apply.
  Status UpdateEntries(
      const std::vector<CDCStateTableEntry>& entries, const bool replace_full_map = false,
      const std::vector<std::string>& keys_to_delete = {},
      CoarseTimePoint deadline = CoarseTimePoint::max()) EXCLUDES(mutex_);
  // Moves the position of the entry of a replication slot that a walsender streams from the CDC
  // table forward to an ack of it, field by field: restart_lsn is one past the commit time that
  // becomes record_id_commit_time, and confirmed_flush_lsn is kept as given. Returns the
  // restart_lsn of the entry after the ack, or the given one if the slot has no entry.
  Result<uint64_t> AdvanceSlotPosition(
      const xrepl::StreamId& stream_id, uint64_t restart_lsn, uint64_t confirmed_flush_lsn)
      EXCLUDES(mutex_);
  Status UpsertEntries(
      const std::vector<CDCStateTableEntry>& entries, const bool replace_full_map = false,
      const std::vector<std::string>& keys_to_delete = {}) EXCLUDES(mutex_);
  // Updates each entry only if its stored data map satisfies all the conditions. If it doesn't,
  // the entry is left unchanged and the call still returns OK.
  Status UpdateEntriesIfDataEntriesEqual(
      const std::vector<CDCStateTableEntry>& entries,
      const std::vector<DataEntryCondition>& data_entry_conditions) EXCLUDES(mutex_);
  Status DeleteEntries(const std::vector<CDCStateTableKey>& entry_keys) EXCLUDES(mutex_);

  Result<CDCStateTableRange> GetTableRange(
      CDCStateTableEntrySelector&& field_filter, Status* iteration_status) EXCLUDES(mutex_);
  // Returns early if the CDC state table doesn't exist.
  Result<CDCStateTableRange> GetTableRangeAsync(
      CDCStateTableEntrySelector&& field_filter, Status* iteration_status) EXCLUDES(mutex_);

  // Returns whether the CDC state table exists. Unlike GetTableRange, doesn't wait for the table to
  // be created or take mutex_, which GetTable() holds exclusively while waiting.
  Result<bool> TableExists();

  // Get a single row from the table. If the row is not found, returns an nullopt.
  Result<std::optional<CDCStateTableEntry>> TryFetchEntry(
      const CDCStateTableKey& key, CDCStateTableEntrySelector&& field_filter = {}) EXCLUDES(mutex_);

  void Shutdown();

 private:
  // Returns ShutdownInProgress if the client initializer published a null client, which happens
  // when the server shuts down before the client could be built.
  Result<client::YBClient&> client();
  Result<std::shared_ptr<client::YBSession>> MakeSession();
  Status WaitForCreateTableToFinishWithCache() REQUIRES(mutex_);
  Status WaitForCreateTableToFinishWithoutCache();
  Result<std::shared_ptr<client::TableHandle>> GetTable() EXCLUDES(mutex_);
  Result<std::shared_ptr<client::TableHandle>> OpenTable();
  // Flushes the session and waits for it, or for the shutdown of this object.
  Status FlushAndWait(client::YBSession& session);
  // Writes the fields of a replication slot's entry only while the stored record_id_commit_time and
  // confirmed_flush_lsn are still the given ones, as one conditional write. Returns whether it was
  // written: false also when the entry does not exist.
  Result<bool> UpdateSlotEntryIfPositionIs(
      const CDCStateTableEntry& entry, uint64_t record_id_commit_time,
      uint64_t confirmed_flush_lsn) EXCLUDES(mutex_);

  // The write is applied only if condition_op and all data_entry_conditions hold.
  template <class CDCEntry>
  Status WriteEntriesAsync(
      const std::vector<CDCEntry>& entries, QLWriteRequestPB::QLStmtType statement_type,
      StdStatusCallback callback, QLOperator condition_op = QL_OP_NOOP,
      const bool replace_full_map = false, const std::vector<std::string>& keys_to_delete = {},
      const std::vector<DataEntryCondition>& data_entry_conditions = {})
      EXCLUDES(mutex_);

  template <class CDCEntry>
  Status WriteEntries(
      const std::vector<CDCEntry>& entries, QLWriteRequestPB::QLStmtType statement_type,
      QLOperator condition_op = QL_OP_NOOP, const bool replace_full_map = false,
      const std::vector<std::string>& keys_to_delete = {},
      const std::vector<DataEntryCondition>& data_entry_conditions = {},
      CoarseTimePoint deadline = CoarseTimePoint::max()) EXCLUDES(mutex_);

  std::shared_mutex mutex_;
  std::shared_future<client::YBClient*> client_future_;

  std::shared_ptr<client::TableHandle> cdc_table_ GUARDED_BY(mutex_);
  std::atomic<bool> table_opened_{false};
  bool created_ GUARDED_BY(mutex_) = false;
  std::shared_ptr<ShutDownState> shutdown_;
};

class CdcStateTableIterator : public client::TableIterator {
 public:
  CdcStateTableIterator() = default;
  explicit CdcStateTableIterator(
      const client::TableHandle* table, const client::TableIteratorOptions& options)
      : TableIterator(table, options), columns_(&options.columns.value()) {}

  Result<CDCStateTableEntry> operator*() const;

 private:
  const std::vector<std::string>* columns_ = nullptr;
};

// CDCStateTableRange a TableRange to iterate over the rows of the table. This supports both
// projection and filtering of the rows.
class CDCStateTableRange {
 public:
  typedef CdcStateTableIterator const_iterator;
  typedef CdcStateTableIterator iterator;

  explicit CDCStateTableRange(
      const std::shared_ptr<client::TableHandle>& table, Status* failure_status,
      std::vector<std::string>&& columns);

  const_iterator begin() const { return CdcStateTableIterator(table_.get(), options_); }
  const_iterator end() const { return CdcStateTableIterator(); }

 private:
  std::shared_ptr<client::TableHandle> table_;
  client::TableIteratorOptions options_;
};

}  // namespace cdc
}  // namespace yb
